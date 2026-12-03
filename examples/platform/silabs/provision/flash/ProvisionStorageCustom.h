/*
 *    Copyright (c) 2026 Project CHIP Authors
 *    All rights reserved.
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */
#pragma once

#include <headers/ProvisionStorage.h>
#include <lib/core/CHIPError.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/Span.h>
#include <platform/CHIPDeviceError.h>
#include <provision/flash/ProvisionStorageFlash.h>

#include <utility>

#if defined(SLI_SI91X_MCU_INTERFACE) && SLI_SI91X_MCU_INTERFACE
#if defined(MQTT_TLS_ENABLE) && MQTT_TLS_ENABLE
#include <MQTTSi91x_lwip.h>
#endif
#endif

namespace chip {
namespace DeviceLayer {
namespace Silabs {
namespace Provision {

/**
 * Invoke @p fn with a ByteSpan of the stored MQTT client private key.
 * The span points into flash and is valid only for the duration of @p fn.
 * Prefer SetMqttTlsContext() when populating an MQTT TLS context.
 */
template <typename F>
CHIP_ERROR WithMqttClientKey(CustomStorage & storage, F && fn)
{
    (void) storage;
    ByteSpan key;
    // Look up via Flash so the raw key never goes through CustomStorage::Get
    // (which denies read-back over the provisioning protocol).
    constexpr uint16_t kMqttClientKeyId = Parameters::ID::kCustomMinId + 7;
    CHIP_ERROR err                      = Flash::GetSpan(kMqttClientKeyId, key);
    if (err == CHIP_DEVICE_ERROR_CONFIG_NOT_FOUND)
    {
        return CHIP_ERROR_NOT_FOUND;
    }
    ReturnErrorOnFailure(err);
    return std::forward<F>(fn)(key);
}

#if defined(SLI_SI91X_MCU_INTERFACE) && SLI_SI91X_MCU_INTERFACE

#if defined(MQTT_TLS_ENABLE) && MQTT_TLS_ENABLE
/**
 * Populate @p context->cert_ctx with zero-copy pointers into flash for the
 * MQTT root CA, client certificate and client private key.
 *
 * The returned pointers remain valid until the next Flash::Set() / Commit().
 * Call this immediately before connect; do not provision concurrently.
 */
CHIP_ERROR SetMqttTlsContext(CustomStorage & storage, mqtt_tls_context_t * context);
#endif

/**
 * Register the provisioned HTTPS OTA root CA (and optional username/password)
 * with sl_net so the HTTP client can use them.
 */
CHIP_ERROR SetHttpsNetCredentials(CustomStorage & storage);

#endif // SLI_SI91X_MCU_INTERFACE

} // namespace Provision
} // namespace Silabs
} // namespace DeviceLayer
} // namespace chip
