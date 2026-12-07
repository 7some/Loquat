// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/software_keyboard.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_software_keyboard.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/os/process.h"
#include "tests/core/system_test_context.h"

namespace {

class RecordingSwkbdFrontend final : public Core::Frontend::SoftwareKeyboardApplet {
public:
    void Close() const override {}
    void InitializeKeyboard(bool is_inline,
                            Core::Frontend::KeyboardInitializeParameters params,
                            SubmitNormalCallback normal_cb,
                            SubmitInlineCallback inline_cb) override {
        last_inline = is_inline;
        last_init_params = std::move(params);
        submit_normal = std::move(normal_cb);
        submit_inline = std::move(inline_cb);
    }
    void ShowNormalKeyboard() const override {}
    void ShowTextCheckDialog(Service::AM::Frontend::SwkbdTextCheckResult,
                             std::u16string) const override {}
    void ShowInlineKeyboard(Core::Frontend::InlineAppearParameters) const override {}
    void HideInlineKeyboard() const override {}
    void InlineTextChanged(Core::Frontend::InlineTextParameters) const override {}
    void ExitKeyboard() const override {}

    bool last_inline{};
    Core::Frontend::KeyboardInitializeParameters last_init_params{};
    SubmitNormalCallback submit_normal;
    SubmitInlineCallback submit_inline;
};

struct SwkbdHarness {
    ScopedSystemTestContext env;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::shared_ptr<Service::AM::Applet> applet;
    RecordingSwkbdFrontend frontend;

    SwkbdHarness() {
        system.Initialize();
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        kernel.Initialize();

        applet = std::make_shared<Service::AM::Applet>(
            system, std::make_unique<Service::Process>(system), false);
        applet->caller_applet_broker = std::make_shared<Service::AM::AppletDataBroker>(system);
    }

    ~SwkbdHarness() {
        applet.reset();
        auto& kernel = system.Kernel();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
        bootstrap.reset();
    }

    void PushIn(std::vector<u8> bytes) {
        applet->caller_applet_broker->GetInData().Push(
            system.Kernel(), std::make_shared<Service::AM::IStorage>(system, std::move(bytes)));
    }

    void PushInteractiveIn(std::vector<u8> bytes) {
        applet->caller_applet_broker->GetInteractiveInData().Push(
            system.Kernel(), std::make_shared<Service::AM::IStorage>(system, std::move(bytes)));
    }

    std::vector<u8> PopInteractiveOut() {
        std::shared_ptr<Service::AM::IStorage> storage;
        REQUIRE(applet->caller_applet_broker->GetInteractiveOutData()
                    .Pop(system.Kernel(), &storage)
                    .IsSuccess());
        REQUIRE(storage != nullptr);
        return storage->GetData();
    }
};

std::vector<u8> MakeCommonArgs(u32 library_version) {
    Service::AM::CommonArguments args{};
    args.arguments_version = Service::AM::CommonArgumentVersion::Version3;
    args.size = Service::AM::CommonArgumentSize::Version3;
    args.library_version = library_version;
    std::vector<u8> out(sizeof(args));
    std::memcpy(out.data(), &args, sizeof(args));
    return out;
}

}

TEST_CASE("SoftwareKeyboard bounds guest storage reads for config, initial string, and requests",
          "[am][swkbd_bounds][swkbd_read_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    SECTION("clamps initial_string offset and length to work_buffer without huge allocation") {
        SwkbdHarness h;
        h.PushIn(MakeCommonArgs(static_cast<u32>(SwkbdAppletVersion::Version524301)));

        SwkbdConfigCommon cfg{};
        cfg.initial_string_offset = 4;
        cfg.initial_string_length = 0x10000000U;
        std::vector<u8> cfg_bytes(sizeof(SwkbdConfigCommon), 0);
        std::memcpy(cfg_bytes.data(), &cfg, sizeof(cfg));
        h.PushIn(std::move(cfg_bytes));

        std::vector<u8> work_buf(8, 0);
        const std::array<char16_t, 2> chars{u'H', u'i'};
        std::memcpy(work_buf.data() + 4, chars.data(), sizeof(chars));
        h.PushIn(std::move(work_buf));

        SoftwareKeyboard swkbd{h.system, h.applet, LibraryAppletMode::AllForeground, h.frontend};
        swkbd.Initialize();
        CHECK(h.frontend.last_init_params.initial_text == u"Hi");
    }

    SECTION("handles short config, short inline init, short Calc, and short V2 flag requests") {
        SwkbdHarness h;
        h.PushIn(MakeCommonArgs(static_cast<u32>(SwkbdAppletVersion::Version524301)));
        h.PushIn(std::vector<u8>{1, 0});

        SoftwareKeyboard swkbd{h.system, h.applet, LibraryAppletMode::PartialForeground, h.frontend};
        swkbd.Initialize();

        std::vector<u8> short_flag(sizeof(SwkbdRequestCommand), 0);
        const auto cmd_changed = SwkbdRequestCommand::SetChangedStringV2Flag;
        std::memcpy(short_flag.data(), &cmd_changed, sizeof(cmd_changed));
        h.PushInteractiveIn(short_flag);
        swkbd.ExecuteInteractive();

        const auto cmd_cursor = SwkbdRequestCommand::SetMovedCursorV2Flag;
        std::memcpy(short_flag.data(), &cmd_cursor, sizeof(cmd_cursor));
        h.PushInteractiveIn(short_flag);
        swkbd.ExecuteInteractive();

        std::vector<u8> short_calc(sizeof(SwkbdRequestCommand) + 4, 0);
        const auto cmd_calc = SwkbdRequestCommand::Calc;
        std::memcpy(short_calc.data(), &cmd_calc, sizeof(cmd_calc));
        h.PushInteractiveIn(short_calc);
        swkbd.ExecuteInteractive();
    }
}

TEST_CASE("SoftwareKeyboard clamps inline reply text to UTF-16 and UTF-8 budgets",
          "[am][swkbd_bounds][swkbd_reply_bounds]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    constexpr std::size_t ReplyBaseSize = sizeof(SwkbdState) + sizeof(SwkbdReplyType);
    constexpr std::size_t ReplyUtf16Size = 0x3EC;
    constexpr std::size_t ReplyUtf8Size = 0x7D4;
    constexpr u32 MaxUtf16Chars = static_cast<u32>(ReplyUtf16Size / sizeof(char16_t));

    SwkbdHarness h;
    h.PushIn(MakeCommonArgs(static_cast<u32>(SwkbdAppletVersion::Version524301)));
    SwkbdInitializeArg init_arg{};
    init_arg.library_applet_mode_flag = 1;
    std::vector<u8> init_bytes(sizeof(init_arg), 0);
    std::memcpy(init_bytes.data(), &init_arg, sizeof(init_arg));
    h.PushIn(std::move(init_bytes));

    SoftwareKeyboard swkbd{h.system, h.applet, LibraryAppletMode::PartialForeground, h.frontend};
    swkbd.Initialize();

    const std::u16string over_utf16(MaxUtf16Chars + 128, u'A');
    const std::u16string over_utf8(ReplyUtf8Size + 128, u'B');
    const std::u16string in_budget = u"Orchid";

    SECTION("UTF-16 replies clamp over-budget text and preserve in-budget text") {
        swkbd.SubmitTextInline(SwkbdReplyType::ChangedString, over_utf16, 7);
        auto reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdChangedStringArg));
        SwkbdChangedStringArg arg{};
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(arg));
        CHECK(arg.text_length == MaxUtf16Chars);
        CHECK(arg.cursor_position == 7);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursor, over_utf16, 3);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdMovedCursorArg));
        SwkbdMovedCursorArg cursor_arg{};
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == MaxUtf16Chars);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedTab, over_utf16, 4);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdMovedTabArg));
        SwkbdMovedTabArg tab_arg{};
        std::memcpy(&tab_arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(tab_arg));
        CHECK(tab_arg.text_length == MaxUtf16Chars);

        swkbd.SubmitTextInline(SwkbdReplyType::DecidedEnter, over_utf16, 5);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdDecidedEnterArg));
        SwkbdDecidedEnterArg enter_arg{};
        std::memcpy(&enter_arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(enter_arg));
        CHECK(enter_arg.text_length == MaxUtf16Chars);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringV2, over_utf16, 8);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdChangedStringArg) + 1);
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(arg));
        CHECK(arg.text_length == MaxUtf16Chars);
        CHECK(reply.back() == 0);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursorV2, over_utf16, 9);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf16Size + sizeof(SwkbdMovedCursorArg) + 1);
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == MaxUtf16Chars);
        CHECK(reply.back() == 0);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedString, in_budget, 6);
        reply = h.PopInteractiveOut();
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf16Size, sizeof(arg));
        CHECK(arg.text_length == in_budget.size());
    }

    SECTION("UTF-8 replies clamp over-budget text and preserve in-budget text") {
        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, over_utf8, 11);
        auto reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdChangedStringArg));
        SwkbdChangedStringArg arg{};
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == ReplyUtf8Size);
        CHECK(arg.cursor_position == 11);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursorUtf8, over_utf8, 12);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdMovedCursorArg));
        SwkbdMovedCursorArg cursor_arg{};
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == ReplyUtf8Size);

        swkbd.SubmitTextInline(SwkbdReplyType::DecidedEnterUtf8, over_utf8, 13);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdDecidedEnterArg));
        SwkbdDecidedEnterArg enter_arg{};
        std::memcpy(&enter_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(enter_arg));
        CHECK(enter_arg.text_length == ReplyUtf8Size);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8V2, over_utf8, 14);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdChangedStringArg) + 1);
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == ReplyUtf8Size);
        CHECK(reply.back() == 0);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursorUtf8V2, over_utf8, 15);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdMovedCursorArg) + 1);
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == ReplyUtf8Size);
        CHECK(reply.back() == 0);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, in_budget, 6);
        reply = h.PopInteractiveOut();
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == in_budget.size());
    }

    SECTION("UTF-8 replies clamp text_length to actually copied multi-byte characters") {
        const std::u16string exact_multibyte(700, u'\u3042');
        constexpr u32 expected_exact_chars = static_cast<u32>(ReplyUtf8Size / 3);
        const std::u16string misaligned_multibyte = u"a" + std::u16string(700, u'\u3042');
        constexpr u32 expected_misaligned_chars = 1 + static_cast<u32>((ReplyUtf8Size - 1) / 3);
        constexpr std::size_t expected_misaligned_bytes =
            1 + static_cast<std::size_t>((ReplyUtf8Size - 1) / 3) * 3;

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, exact_multibyte, 10);
        auto reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdChangedStringArg));
        SwkbdChangedStringArg arg{};
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == expected_exact_chars);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, misaligned_multibyte, 11);
        reply = h.PopInteractiveOut();
        REQUIRE(reply.size() == ReplyBaseSize + ReplyUtf8Size + sizeof(SwkbdChangedStringArg));
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == expected_misaligned_chars);
        for (std::size_t i = expected_misaligned_bytes; i < ReplyUtf8Size; ++i) {
            CHECK(reply[ReplyBaseSize + i] == 0);
        }

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursorUtf8, misaligned_multibyte, 12);
        reply = h.PopInteractiveOut();
        SwkbdMovedCursorArg cursor_arg{};
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == expected_misaligned_chars);

        swkbd.SubmitTextInline(SwkbdReplyType::DecidedEnterUtf8, misaligned_multibyte, 13);
        reply = h.PopInteractiveOut();
        SwkbdDecidedEnterArg enter_arg{};
        std::memcpy(&enter_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(enter_arg));
        CHECK(enter_arg.text_length == expected_misaligned_chars);

        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8V2, misaligned_multibyte, 14);
        reply = h.PopInteractiveOut();
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == expected_misaligned_chars);

        swkbd.SubmitTextInline(SwkbdReplyType::MovedCursorUtf8V2, misaligned_multibyte, 15);
        reply = h.PopInteractiveOut();
        std::memcpy(&cursor_arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(cursor_arg));
        CHECK(cursor_arg.text_length == expected_misaligned_chars);

        const std::u16string two_byte_over(1100, u'\u00E9');
        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, two_byte_over, 16);
        reply = h.PopInteractiveOut();
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == static_cast<u32>(ReplyUtf8Size / 2));

        std::u16string four_byte_over;
        for (int i = 0; i < 600; ++i) {
            four_byte_over += u"\U0001F600";
        }
        swkbd.SubmitTextInline(SwkbdReplyType::ChangedStringUtf8, four_byte_over, 17);
        reply = h.PopInteractiveOut();
        std::memcpy(&arg, reply.data() + ReplyBaseSize + ReplyUtf8Size, sizeof(arg));
        CHECK(arg.text_length == static_cast<u32>((ReplyUtf8Size / 4) * 2));
    }
}
