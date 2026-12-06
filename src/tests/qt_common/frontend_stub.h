// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>

#include "qt_common/abstract/frontend.h"

namespace QtCommonTestStub {

struct MessageRecord {
    QtCommon::Frontend::Icon icon{};
    QString title;
    QString text;
};

class ScopedFrontendStub {
public:
    ScopedFrontendStub();
    ~ScopedFrontendStub();

    void SetNextTextInput(const QString& value);
    void SetNextChoice(int value);
    const std::vector<MessageRecord>& Messages() const;
    void ClearMessages();
};

}
