// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/loader/nup.h"

#include <algorithm>
#include <cstring>

#include "common/logging.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/deconstructed_rom_directory.h"

namespace Loader {

namespace {

using FileSys::NupContainer;

// NACP stores 16 uncompressed language entries; map BCP-47 tags onto them.
struct LanguageSlot {
    std::string_view tag;
    std::size_t index;
};

constexpr std::array<LanguageSlot, 18> LanguageSlots{{
    {"en-us", 0},
    {"en-gb", 1},
    {"ja", 2},
    {"fr", 3},
    {"de", 4},
    {"es-419", 5},
    {"es", 6},
    {"it", 7},
    {"nl", 8},
    {"fr-ca", 9},
    {"pt", 10},
    {"ru", 11},
    {"ko", 12},
    {"zh-hant", 13},
    {"zh-hans", 14},
    {"pt-br", 15},
    {"pl", 16},
    {"th", 17},
}};

void CopyNameToEntry(FileSys::LanguageEntry& entry, std::string_view name) {
    const std::size_t length = std::min(name.size(), entry.application_name.size() - 1);
    std::memcpy(entry.application_name.data(), name.data(), length);
    entry.application_name[length] = '\0';
}

void CopyDeveloperToEntry(FileSys::LanguageEntry& entry, std::string_view developer) {
    const std::size_t length = std::min(developer.size(), entry.developer_name.size() - 1);
    std::memcpy(entry.developer_name.data(), developer.data(), length);
    entry.developer_name[length] = '\0';
}

std::unique_ptr<FileSys::NACP> BuildNacp(const NupContainer::PackageInfo& base,
                                         const std::string& version) {
    if (!base.nacp.empty()) {
        return std::make_unique<FileSys::NACP>(
            std::make_shared<FileSys::VectorVfsFile>(base.nacp, "control.nacp"));
    }
    // A package without a title name is still named after the dump it was made from.
    const std::string& effective_title =
        !base.title_name.empty() ? base.title_name : base.source_dump;
    if (effective_title.empty() && base.localized_titles.empty() && base.publisher.empty() &&
        version.empty()) {
        return nullptr;
    }
    auto nacp = std::make_unique<FileSys::NACP>();
    nacp->raw.supported_languages = static_cast<FileSys::SupportedLanguage>(0x3FFFF);

    for (const auto& [lang, name] : base.localized_titles) {
        for (const auto& slot : LanguageSlots) {
            // The uncompressed RawNACP only stores 16 entries; Polish/Thai exist
            // only in the compressed format, so they fall back to the default.
            if (slot.index < 16 && slot.tag == lang) {
                CopyNameToEntry(nacp->raw.language_entries.language_entries[slot.index], name);
            }
        }
    }
    if (!effective_title.empty()) {
        CopyNameToEntry(nacp->raw.language_entries.language_entries[0], effective_title);
    }
    if (!base.publisher.empty()) {
        for (auto& entry : nacp->raw.language_entries.language_entries) {
            CopyDeveloperToEntry(entry, base.publisher);
        }
    }
    if (!version.empty()) {
        const std::size_t length = std::min(version.size(), nacp->raw.version_string.size() - 1);
        std::memcpy(nacp->raw.version_string.data(), version.data(), length);
        nacp->raw.version_string[length] = '\0';
    }
    nacp->raw.save_data_owner_id = base.title_id;

    nacp->language_entries.resize(16);
    std::memcpy(nacp->language_entries.data(), nacp->raw.language_entries.language_entries.data(),
                sizeof(nacp->raw.language_entries.language_entries));
    return nacp;
}

std::optional<u64> ExeFSProgramId(const FileSys::VirtualDir& exefs) {
    const auto npdm = exefs ? exefs->GetFile("main.npdm") : nullptr;
    FileSys::ProgramMetadata metadata;
    if (npdm && metadata.Load(npdm) == ResultStatus::Success)
        return metadata.GetTitleID();
    return std::nullopt;
}

bool SameApplication(u64 left, u64 right) {
    return FileSys::GetBaseTitleID(FileSys::WithPlatformOf(left, right)) ==
           FileSys::GetBaseTitleID(right);
}

enum class ProgramSource { Package, LegacyBase, LegacySibling, EmbeddedEdition, Numbered };

struct ProgramCandidate {
    std::size_t package;
    FileSys::VirtualDir exefs;
    u64 id;
    ProgramSource source;
    FileSys::VirtualDir embedded;
};

std::string DecodeVersion(u32 version) {
    if (version == 0) {
        return {};
    }
    return fmt::format("{}.{}.{}", version >> 16, (version >> 8) & 0xFF, version & 0xFF);
}

} // namespace

NupBootProgram SelectNupBootProgram(FileSys::NupContainer& nup,
                                    std::optional<std::size_t> switched_index,
                                    u64 target_program_id) {
    NupBootProgram boot;
    const auto& packages = nup.GetPackages();
    const auto updates = nup.EnabledUpdatePackages();
    boot.eligible.resize(packages.size());
    for (const auto index : updates)
        boot.eligible[index] = true;
    boot.base_index = nup.FindBasePackage();
    const bool base_has_program = boot.base_index && nup.HasProgramExeFS(*boot.base_index);
    auto primary = boot.base_index;
    if (!base_has_program) {
        const auto code =
            std::ranges::find_if(updates, [&](auto index) { return nup.HasProgramExeFS(index); });
        if (code != updates.end()) {
            primary = *code;
        }
    }
    if (!primary) {
        return boot;
    }
    const u64 family =
        ExeFSProgramId(nup.GetExeFSDir(*primary)).value_or(packages[*primary].title_id);
    std::optional<std::size_t> edition, ordinary;
    std::vector<ProgramCandidate> candidates;
    const auto add = [&](std::size_t i, FileSys::VirtualDir exefs, u64 fallback,
                         ProgramSource source, FileSys::VirtualDir embedded = {}) {
        if (!exefs || !exefs->GetFile("main") || !exefs->GetFile("main.npdm")) {
            return;
        }
        const auto metadata_id = ExeFSProgramId(exefs);
        const auto id = metadata_id.value_or(fallback);
        if (!metadata_id && packages[i].kind == NupContainer::PackageKind::Base &&
            fallback != packages[i].title_id) {
            source = ProgramSource::LegacyBase;
        }
        if (SameApplication(id, family)) {
            candidates.push_back({i, std::move(exefs), id, source, std::move(embedded)});
        }
    };
    for (const auto i : updates) {
        if (packages[i].title_id && !SameApplication(packages[i].title_id, family)) {
            continue;
        }
        auto& active = nup.IsEditionUpdate(i) ? edition : ordinary;
        if (!active) {
            active = i;
        }
        const auto exefs = nup.GetExeFSDir(i);
        if (!base_has_program && !nup.IsEditionProgram(i) && (packages[i].title_id >> 56) == 1) {
            auto dir = nup.GetPackageSubdirectory(i, "program1");
            if (!dir) {
                const auto wrapper = nup.GetPackageSubdirectory(i, "program");
                if (wrapper) {
                    dir = wrapper->GetSubdirectory("program1");
                    if (!dir) {
                        dir = wrapper->GetSubdirectory("1");
                    }
                }
            }
            const auto native = dir ? dir->GetSubdirectory("exefs") : nullptr;
            const auto npdm = native ? native->GetFile("main.npdm") : nullptr;
            FileSys::ProgramMetadata metadata;
            if (npdm && metadata.Load(npdm) == ResultStatus::Success && metadata.IsSwitch2() &&
                metadata.GetTitleID() ==
                    FileSys::GetBaseTitleIDWithProgramIndex(
                        FileSys::WithPlatformOf(packages[i].title_id, 0x0400000000000000ULL), 1)) {
                add(i, native, metadata.GetTitleID(), ProgramSource::EmbeddedEdition, dir);
            }
        }
        if (switched_index && *switched_index > 1) {
            const auto wrapper = nup.GetPackageSubdirectory(i, "program");
            const auto dir =
                wrapper ? wrapper->GetSubdirectory(std::to_string(*switched_index)) : nullptr;
            if (dir) {
                add(i, dir->GetSubdirectory("exefs"), 0, ProgramSource::Numbered, dir);
            }
        }
        add(i, exefs, packages[i].title_id, ProgramSource::Package);
        add(i, nup.GetLegacyExeFSDir(i), FileSys::GetBaseTitleID(family),
            ProgramSource::LegacySibling);
    }
    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (packages[i].kind == NupContainer::PackageKind::Base) {
            const auto fallback = i == boot.base_index && edition && nup.IsEditionProgram(*edition)
                                      ? FileSys::GetBaseTitleID(family)
                                      : packages[i].title_id;
            add(i, nup.GetExeFSDir(i), fallback, ProgramSource::Package);
        }
    }
    const auto matches = [&](const ProgramCandidate& c) {
        if (!switched_index) {
            return true;
        }
        if (target_program_id && c.id != target_program_id) {
            return false;
        }
        return c.id - FileSys::GetBaseTitleID(c.id) == *switched_index;
    };
    auto chosen = std::ranges::find_if(candidates, matches);
    if (chosen == candidates.end()) {
        return boot;
    }
    if (!switched_index) {
        const auto native =
            std::ranges::find_if(candidates, [](const auto& c) { return (c.id >> 56) == 4; });
        if (native != candidates.end()) {
            chosen = native;
        }
    }
    if ((!switched_index || !target_program_id) &&
        chosen->id == FileSys::GetBaseTitleID(chosen->id)) {
        const auto platform = switched_index ? 1ULL : family >> 56;
        const auto preferred = std::ranges::find_if(candidates, [&](const auto& c) {
            return c.id == FileSys::GetBaseTitleID(c.id) && (c.id >> 56) == platform;
        });
        if (preferred != candidates.end()) {
            chosen = preferred;
        }
    }

    const auto i = chosen->package;
    const bool is_base = packages[i].kind == NupContainer::PackageKind::Base;
    const bool secondary_base = is_base && i != boot.base_index;
    const bool native = (chosen->id >> 56) == 4 && chosen->source != ProgramSource::LegacyBase;
    boot.code_package = i;
    boot.program_id = chosen->id;
    boot.exefs = chosen->exefs;
    boot.edition_program = nup.IsEditionProgram(i) && chosen->source == ProgramSource::Package;
    if (switched_index == std::size_t{0}) {
        boot.switch1_program = !native && (edition || secondary_base ||
                                           chosen->source == ProgramSource::LegacySibling);
    }
    if (is_base) {
        if (secondary_base) {
            boot.base_romfs_only = true;
        } else if (boot.switch1_program) {
            boot.base_romfs_only = !ordinary;
        }
        boot.base_index = i;
    }
    boot.update_index = native && edition ? edition : ordinary;
    boot.data_update_index = ordinary;
    if (!boot.base_index) {
        boot.local_data_index = i;
        if (!boot.update_index) {
            boot.update_index = i;
        }
    }
    boot.edition_data_source = i;
    if (chosen->source == ProgramSource::LegacySibling) {
        boot.update_index = i;
        boot.local_data_index = i;
        boot.control = nup.GetLegacyControl(i);
    } else if (chosen->source == ProgramSource::Numbered) {
        boot.edition_romfs = chosen->embedded->GetSubdirectory("romfs");
        for (auto path : {"exefs/control.nacp", "control/control.nacp", "control.nacp"}) {
            if (auto control = chosen->embedded->GetFileRelative(path)) {
                boot.control = std::move(control);
                break;
            }
        }
    } else if (chosen->source == ProgramSource::EmbeddedEdition) {
        boot.edition_overlay = chosen->embedded->GetSubdirectory("romfs");
        for (const auto path : {"control/Acd_1/control.nacp", "exefs/control.nacp",
                                "control/control.nacp", "control.nacp"}) {
            if (auto control = chosen->embedded->GetFileRelative(path)) {
                boot.control = std::move(control);
                break;
            }
        }
        if (!boot.control) {
            auto controls = nup.GetPackageSubdirectory(i, "control");
            const auto local = controls ? controls->GetFileRelative("Acd_1/control.nacp") : nullptr;
            if (local && local->GetSize() == sizeof(FileSys::RawNACP)) {
                boot.control = local;
            }
        }
    } else if (native && edition && !secondary_base) {
        boot.edition_data_source = edition;
        auto data = nup.GetEditionRomFSDir(*edition);
        const bool nested = nup.IsEditionProgram(*edition) || data != nullptr;
        if (!nested) {
            data = nup.GetRomFSDir(*edition);
        } else if (nup.GetRomFSDir(*edition)) {
            boot.local_data_index = edition;
        }
        if (nup.GetLegacyExeFSDir(*edition)) {
            boot.edition_romfs = std::move(data);
        } else {
            boot.edition_overlay = std::move(data);
        }
    }
    if (boot.base_romfs_only) {
        boot.update_index.reset();
        boot.data_update_index.reset();
        boot.local_data_index.reset();
    }
    if (boot.control)
        boot.control_source = i;
    if (boot.switch1_program && boot.base_index &&
        (!ordinary || packages[*ordinary].nacp.empty())) {
        if (!boot.control) {
            boot.control = nup.GetLegacyControl(*boot.base_index);
            boot.control_source = boot.base_index;
        }
    }
    boot.program_index =
        is_base || !base_has_program ||
                (chosen->id != packages[*boot.base_index].title_id && !packages[i].nacp.empty())
            ? i
            : *boot.base_index;
    if (chosen->source == ProgramSource::LegacySibling && base_has_program) {
        boot.program_index = boot.base_index;
    }
    return boot;
}

AppLoader_NUP::AppLoader_NUP(FileSys::VirtualFile file_, std::optional<std::size_t> switched_index,
                             u64 target_program_id)
    : AppLoader(std::move(file_)), nup(std::make_unique<NupContainer>(file)) {
    if (nup->GetStatus() != ResultStatus::Success) {
        return;
    }

    auto boot = SelectNupBootProgram(*nup, switched_index, target_program_id);
    eligible_updates = std::move(boot.eligible);
    update_index = boot.update_index;
    if (!boot.program_index || boot.exefs == nullptr) {
        LOG_ERROR(Loader, "NUP container has no package with a usable ExeFS");
        return;
    }

    const auto& program = nup->GetPackages()[*boot.program_index];
    base_title_id = boot.program_id;
    const auto exefs = boot.exefs;
    if (!exefs->GetFile("main") || !exefs->GetFile("main.npdm")) {
        return;
    }
    has_program = true;
    secondary_loader = std::make_unique<AppLoader_DeconstructedRomDirectory>(exefs, true);
    base_index = boot.base_index;
    data_update_index = boot.data_update_index;
    local_data_index = boot.local_data_index;
    used_packages.resize(nup->GetPackages().size());
    executable_package = boot.code_package;
    if (boot.edition_romfs || boot.edition_overlay) {
        used_packages[*boot.edition_data_source] = true;
    }
    if (!boot.edition_romfs || FileSys::GetBaseTitleID(base_title_id) != base_title_id) {
        for (const auto index : {boot.local_data_index, boot.data_update_index}) {
            if (index && nup->GetRomFSDir(*index))
                used_packages[*index] = true;
        }
    }
    edition_romfs = std::move(boot.edition_romfs);
    legacy_edition_overlay = std::move(boot.edition_overlay);
    base_romfs_only = boot.base_romfs_only;

    if (update_index && !base_romfs_only) {
        const auto& update = nup->GetPackages()[*update_index];
        display_version =
            update.display_version.empty() ? DecodeVersion(update.version) : update.display_version;
    } else {
        display_version = program.display_version.empty() ? DecodeVersion(program.version)
                                                          : program.display_version;
    }
    const auto& control_package = [&]() -> const NupContainer::PackageInfo& {
        if (!update_index || base_romfs_only) {
            return program;
        }
        const auto& patch = nup->GetPackages()[*update_index];
        if (patch.nacp.empty()) {
            return program;
        }
        const bool edition_update = nup->IsEditionUpdate(*update_index);
        const bool matches_platform = (base_title_id >> 56) == (edition_update ? 4u : 1u);
        const bool ordinary_base = !edition_update && patch.title_id == base_title_id &&
                                   base_title_id == FileSys::GetBaseTitleID(base_title_id);
        return matches_platform || ordinary_base ? patch : program;
    }();
    if (boot.control && boot.control_source)
        used_packages[*boot.control_source] = true;
    if (!boot.control && !control_package.nacp.empty())
        used_packages[&control_package - nup->GetPackages().data()] = true;
    nacp_file = boot.control ? std::make_unique<FileSys::NACP>(boot.control)
                             : BuildNacp(control_package, display_version);
    if (!boot.control && !control_package.nacp.empty()) {
        title_override = control_package.title_name;
    }
    if (nacp_file != nullptr) {
        const auto& packages = nup->GetPackages();
        const auto has_icon = [](const NupContainer::PackageInfo& package) {
            return !package.icon.empty() || !package.localized_icons.empty();
        };
        const NupContainer::PackageInfo* icon_package = nullptr;
        for (const auto* candidate : {&control_package, &program}) {
            if (has_icon(*candidate)) {
                icon_package = candidate;
                break;
            }
        }
        if (icon_package == nullptr) {
            for (const auto& package : packages) {
                if (FileSys::SameTitleOnAnyPlatform(package.title_id, base_title_id) &&
                    has_icon(package)) {
                    icon_package = &package;
                    break;
                }
            }
        }
        if (icon_package != nullptr && !icon_package->icon.empty()) {
            icon_file = std::make_shared<FileSys::VectorVfsFile>(icon_package->icon, "icon.dat");
        } else if (icon_package != nullptr) {
            for (const auto& [lang, icon] : icon_package->localized_icons) {
                if (lang == "en-us") {
                    icon_file =
                        std::make_shared<FileSys::VectorVfsFile>(icon, "icon_" + lang + ".dat");
                    break;
                }
            }
            if (icon_file == nullptr && !icon_package->localized_icons.empty()) {
                icon_file = std::make_shared<FileSys::VectorVfsFile>(
                    icon_package->localized_icons.front().second, "icon.dat");
            }
        }
    }
}

void AppLoader_NUP::PrepareForLaunch(Core::System& system) {
    if (secondary_loader) {
        PrepareChild(*secondary_loader, system);
    }
}

AppLoader_NUP::~AppLoader_NUP() = default;

FileType AppLoader_NUP::IdentifyType(const FileSys::VirtualFile& nup_file) {
    return FileSys::NupContainer::IsNupFile(nup_file) ? FileType::NUP : FileType::Error;
}

AppLoader::LoadResult AppLoader_NUP::Load(Kernel::KProcess& process, Core::System& system) {
    if (is_loaded) {
        return {ResultStatus::ErrorAlreadyLoaded, {}};
    }
    if (nup->GetStatus() != ResultStatus::Success) {
        return {nup->GetStatus(), {}};
    }
    if (!has_program || secondary_loader == nullptr) {
        return {ResultStatus::ErrorNUPNoBasePackage, {}};
    }

    const auto result = secondary_loader->Load(process, system);
    if (result.first != ResultStatus::Success) {
        return result;
    }

    if (RegisterProcessRomFS(system, process.GetProcessId()).IsError()) {
        return {ResultStatus::ErrorNotInitialized, {}};
    }

    is_loaded = true;
    return result;
}
Result AppLoader_NUP::RegisterProcessRomFS(Core::System& system, u64 process_id) {
    // Switch 2 edition programs can retain their Switch 1 application's DLC IDs.
    const u64 addon_application_id = nacp_file && nacp_file->GetDLCBaseTitleId() != 0
                                         ? FileSys::GetBaseTitleID(nacp_file->GetDLCBaseTitleId())
                                         : base_title_id;
    const auto upgrade_pack = nup->FindUpgradePack(base_title_id);
    const auto upgrade_pack_id =
        upgrade_pack ? std::optional{FileSys::WithPlatformOf(
                           nup->GetPackages()[*upgrade_pack].title_id, addon_application_id)}
                     : std::nullopt;
    const bool dlc_enabled = !FileSys::IsAddonDisabled(base_title_id, "DLC");
    std::vector<FileSys::BootContent> boot_content;
    for (auto& [id, romfs] : nup->GetAddonRomFS(addon_application_id)) {
        const bool is_upgrade_pack = id == upgrade_pack_id;
        if (dlc_enabled || is_upgrade_pack) {
            boot_content.push_back(
                {id, FileSys::ContentRecordType::Data, std::move(romfs), is_upgrade_pack});
        }
    }
    for (auto& [id, romfs] : nup->GetSiblingProgramRomFS(base_index)) {
        boot_content.push_back({id, FileSys::ContentRecordType::Program, std::move(romfs)});
    }
    if ((edition_romfs || legacy_edition_overlay) &&
        base_title_id != FileSys::GetBaseTitleID(base_title_id)) {
        if (auto legacy = MergedLegacyRomFS()) {
            boot_content.push_back({FileSys::GetBaseTitleIDWithProgramIndex(base_title_id, 0),
                                    FileSys::ContentRecordType::Program, std::move(legacy)});
        }
    }

    auto& fs = system.GetFileSystemController();
    R_TRY(fs.RegisterProcess(
        process_id, base_title_id,
        std::make_shared<FileSys::RomFSFactory>(*this, system.GetContentProvider(), fs)));
    R_RETURN(fs.SetProcessBootContent(process_id, std::move(boot_content)));
}

ResultStatus AppLoader_NUP::VerifyIntegrity(std::function<bool(size_t, size_t)> progress_callback) {
    if (nup->GetStatus() != ResultStatus::Success) {
        return nup->GetStatus();
    }
    return nup->VerifyIntegrity(std::move(progress_callback));
}

std::vector<FileSys::Patch> AppLoader_NUP::ReadEmbeddedPatches() const {
    std::vector<FileSys::Patch> patches;
    if (nup->GetStatus() != ResultStatus::Success) {
        return patches;
    }
    const auto& packages = nup->GetPackages();
    const auto required = nup->RequiredUpdatePackage();

    // Every update is listed, newest first, so the Add-Ons tab can pick an older one or none.
    std::vector<std::size_t> updates;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (packages[i].kind == NupContainer::PackageKind::Update) {
            updates.push_back(i);
        }
    }
    std::ranges::sort(updates, [&](std::size_t a, std::size_t b) {
        return packages[a].version > packages[b].version;
    });
    for (const auto index : updates) {
        const auto& package = packages[index];
        // A Switch 2 build packed as the update of a Switch 1 base (Super Mario Galaxy 2) is the
        // game's Switch 2 Edition; switching it off boots the Switch 1 version.
        const bool edition = nup->IsEditionUpdate(index);
        patches.push_back({.enabled = (index < used_packages.size() && used_packages[index]) ||
                                      (executable_package == index && !used_external_update),
                           .name = edition ? "Switch 2 Edition" : "Update",
                           .version = package.display_version.empty()
                                          ? DecodeVersion(package.version)
                                          : package.display_version,
                           .type = FileSys::PatchType::Update,
                           .program_id = base_title_id,
                           .title_id = package.title_id,
                           .source = FileSys::PatchSource::Embedded,
                           .numeric_version = package.version,
                           .edition_update = edition,
                           .explicitly_disabled = !eligible_updates[index],
                           .required_for_start = required == index});
    }
    if (has_program && std::ranges::none_of(patches, &FileSys::Patch::edition_update) &&
        (base_title_id >> 56) == 0x04 && FileSys::GetBaseTitleID(base_title_id) != base_title_id) {
        patches.push_back({.enabled = true,
                           .name = "Switch 2 Edition",
                           .version = {},
                           .type = FileSys::PatchType::Edition,
                           .program_id = base_title_id,
                           .title_id = base_title_id,
                           .source = FileSys::PatchSource::Embedded});
    }
    const u64 application_id = nacp_file && nacp_file->GetDLCBaseTitleId() != 0
                                   ? FileSys::GetBaseTitleID(nacp_file->GetDLCBaseTitleId())
                                   : base_title_id;
    const auto upgrade_pack = nup->FindUpgradePack(base_title_id);
    if (upgrade_pack) {
        const auto& package = packages[*upgrade_pack];
        patches.push_back({.enabled = true,
                           .name = "Switch 2 Upgrade Pack",
                           .version = DecodeVersion(package.version),
                           .type = FileSys::PatchType::Edition,
                           .program_id = base_title_id,
                           .title_id = package.title_id,
                           .source = FileSys::PatchSource::Embedded,
                           .numeric_version = package.version});
    }
    const bool dlc_enabled = !FileSys::IsAddonDisabled(base_title_id, "DLC");
    for (const auto index : nup->FindAddonPackages(application_id)) {
        const auto& package = packages[index];
        if (upgrade_pack && package.title_id == packages[*upgrade_pack].title_id) {
            continue;
        }
        patches.push_back({.enabled = dlc_enabled,
                           .name = "DLC",
                           .version = fmt::format("{}", package.title_id & 0x7FF),
                           .type = FileSys::PatchType::DLC,
                           .program_id = application_id,
                           .title_id = package.title_id,
                           .source = FileSys::PatchSource::Embedded,
                           .numeric_version = package.version});
    }
    return patches;
}

FileSys::VirtualDir AppLoader_NUP::MergedLegacyRomFS() {
    const auto base_romfs = base_index ? nup->GetRomFSDir(*base_index) : FileSys::VirtualDir{};
    const auto update_romfs = data_update_index && !base_romfs_only
                                  ? nup->GetRomFSDir(*data_update_index)
                                  : FileSys::VirtualDir{};
    // A standalone update carries the complete merged tree; a base+update pair
    // overlays the update onto the base (SPEC §4.1.4).
    auto merged = NupContainer::MergeShadowDirs(base_romfs, update_romfs);
    if (local_data_index && local_data_index != data_update_index) {
        merged = NupContainer::MergeShadowDirs(merged, nup->GetRomFSDir(*local_data_index));
    }
    return merged;
}

ResultStatus AppLoader_NUP::ReadRomFS(FileSys::VirtualFile& out_file) {
    auto merged = edition_romfs
                      ? edition_romfs
                      : NupContainer::MergeShadowDirs(MergedLegacyRomFS(), legacy_edition_overlay);
    if (!base_romfs_only) {
        if (const auto pack_index = nup->FindUpgradePack(base_title_id)) {
            LOG_INFO(Loader, "NUP upgrade pack {:016X} layered over the update",
                     nup->GetPackages()[*pack_index].title_id);
            merged = NupContainer::MergeShadowDirs(merged, nup->GetRomFSDir(*pack_index));
        }
    }
    if (merged == nullptr) {
        return ResultStatus::ErrorNoRomFS;
    }
    out_file = FileSys::CreateRomFS(merged);
    if (out_file == nullptr) {
        return ResultStatus::ErrorNoRomFS;
    }
    return ResultStatus::Success;
}

bool AppLoader_NUP::IsRomFSUpdatable() const {
    // The update is already merged into the exposed RomFS.
    return false;
}

ResultStatus AppLoader_NUP::ReadProgramId(u64& out_program_id) {
    if (!has_program) {
        return ResultStatus::ErrorNotInitialized;
    }
    out_program_id = base_title_id;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadProgramIds(std::vector<u64>& out_program_ids) {
    if (!has_program) {
        return ResultStatus::ErrorNotInitialized;
    }
    out_program_ids.push_back(base_title_id);
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadProgramMetadata(FileSys::ProgramMetadata& out) {
    return secondary_loader ? secondary_loader->ReadProgramMetadata(out)
                            : ResultStatus::ErrorNotInitialized;
}

ResultStatus AppLoader_NUP::ReadIcon(std::vector<u8>& buffer) {
    if (icon_file == nullptr) {
        return ResultStatus::ErrorNoIcon;
    }
    buffer = icon_file->ReadAllBytes();
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadTitle(std::string& title) {
    if (nacp_file == nullptr) {
        return ResultStatus::ErrorNoControl;
    }
    title = title_override.empty() ? nacp_file->GetApplicationName() : title_override;
    if (title.empty()) {
        return ResultStatus::ErrorNoControl;
    }
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadDisplayVersion(std::string& version) {
    if (nacp_file == nullptr) {
        return ResultStatus::ErrorNoControl;
    }
    // Keep authentic control bytes intact while honoring the selected update and UI overrides.
    version = display_version.empty() ? nacp_file->GetVersionString() : display_version;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadControlData(FileSys::NACP& control) {
    if (nacp_file == nullptr) {
        return ResultStatus::ErrorNoControl;
    }
    control = *nacp_file;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadNSOModules(Modules& modules) {
    if (secondary_loader == nullptr) {
        return ResultStatus::ErrorNotInitialized;
    }
    return secondary_loader->ReadNSOModules(modules);
}

} // namespace Loader
