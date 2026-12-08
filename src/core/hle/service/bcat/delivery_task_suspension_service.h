// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/hle/service/cmif_types.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/service.h"

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
class KReadableEvent;
}

namespace Service::BCAT {

class IDeliveryTaskSuspensionService final
    : public ServiceFramework<IDeliveryTaskSuspensionService> {
public:
    explicit IDeliveryTaskSuspensionService(Core::System& system_);
    ~IDeliveryTaskSuspensionService() override;

private:
    Result GetEvent(OutCopyHandle<Kernel::KReadableEvent> out_event);

    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* suspension_event;
};

}
