// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include "qt_common/abstract/frontend.h"
#include "qt_common/abstract/progress.h"
#include "tests/qt_common/frontend_stub.h"

namespace {

QString g_next_text_input;
int g_next_choice = -1;
std::vector<QtCommonTestStub::MessageRecord> g_messages;

}

namespace QtCommonTestStub {

ScopedFrontendStub::ScopedFrontendStub() {
    g_next_text_input.clear();
    g_next_choice = -1;
    g_messages.clear();
}

ScopedFrontendStub::~ScopedFrontendStub() {
    g_next_text_input.clear();
    g_next_choice = -1;
    g_messages.clear();
}

void ScopedFrontendStub::SetNextTextInput(const QString& value) {
    g_next_text_input = value;
}

void ScopedFrontendStub::SetNextChoice(int value) {
    g_next_choice = value;
}

const std::vector<MessageRecord>& ScopedFrontendStub::Messages() const {
    return g_messages;
}

void ScopedFrontendStub::ClearMessages() {
    g_messages.clear();
}

}

namespace QtCommon::Frontend {

StandardButton ShowMessage(Icon icon, const QString& title, const QString& text, StandardButtons,
                           QObject*) {
    g_messages.push_back(QtCommonTestStub::MessageRecord{
        .icon = icon,
        .title = title,
        .text = text,
    });
    return StandardButton::Ok;
}

const QString GetTextInput(const QString&, const QString&, const QString& defaultText) {
    return g_next_text_input.isNull() ? defaultText : g_next_text_input;
}

int Choice(const QString&, const QString&, const QStringList&) {
    return g_next_choice;
}

std::unique_ptr<QtProgressDialog> newProgressDialog(const QString&, const QString&, int, int,
                                                    Qt::WindowFlags) {
    return nullptr;
}

QtProgressDialog* newProgressDialogPtr(const QString&, const QString&, int, int, Qt::WindowFlags) {
    return nullptr;
}

}
