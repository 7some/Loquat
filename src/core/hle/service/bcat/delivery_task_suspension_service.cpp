// SPDX-FileCopyrightText: Copyright 2026 Orchid contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/hle/kernel/k_event.h"
#include "core/hle/service/bcat/delivery_task_suspension_service.h"
#include "core/hle/service/cmif_serialization.h"

namespace Service::BCAT {

IDeliveryTaskSuspensionService::IDeliveryTaskSuspensionService(Core::System& system_)
    : ServiceFramework{system_, "IDeliveryTaskSuspensionService"},
      service_context{system_, "IDeliveryTaskSuspensionService"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, D<&IDeliveryTaskSuspensionService::GetEvent>, "GetEvent"},
    };
    // clang-format on

    RegisterHandlers(functions);
    suspension_event = service_context.CreateEvent("IDeliveryTaskSuspensionService::Event");
    suspension_event->Signal(system_.Kernel());
}

IDeliveryTaskSuspensionService::~IDeliveryTaskSuspensionService() {
    service_context.CloseEvent(suspension_event);
}

Result IDeliveryTaskSuspensionService::GetEvent(OutCopyHandle<Kernel::KReadableEvent> out_event) {
    LOG_DEBUG(Service_BCAT, "called");

    *out_event = &suspension_event->GetReadableEvent();
    R_SUCCEED();
}

}
