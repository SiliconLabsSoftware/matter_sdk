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
#include <provision/flash/ProvisionStorageCustom.h>

#include <headers/ProvisionStorage.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/Span.h>
#include <platform/CHIPDeviceError.h>
#include <provision/flash/ProvisionStorageFlash.h>

#include <cstring>

#if defined(SLI_SI91X_MCU_INTERFACE) && SLI_SI91X_MCU_INTERFACE
extern "C" {
#include <sl_net.h>
#include <sl_net_constants.h>
#include <sl_status.h>
}
#endif

namespace chip {
namespace DeviceLayer {
namespace Silabs {
namespace Provision {

namespace {
// MQTT Configuration (custom IDs 0x0002..0x0009)
constexpr uint16_t kMqttRootCa        = Parameters::ID::kMinCustomId + 1; // 0x0002
constexpr uint16_t kMqttServerAddress = Parameters::ID::kMinCustomId + 2;
constexpr uint16_t kMqttServerPort    = Parameters::ID::kMinCustomId + 3;
constexpr uint16_t kMqttClientId      = Parameters::ID::kMinCustomId + 4;
constexpr uint16_t kMqttUsername      = Parameters::ID::kMinCustomId + 5;
constexpr uint16_t kMqttPassword      = Parameters::ID::kMinCustomId + 6;
constexpr uint16_t kMqttClientKey     = Parameters::ID::kMinCustomId + 7;
constexpr uint16_t kMqttClientCert    = Parameters::ID::kMinCustomId + 8;
// HTTPS OTA Configuration (custom IDs 0x000c..0x000f)
constexpr uint16_t kHttpsRootCa   = Parameters::ID::kMinCustomId + 11;
constexpr uint16_t kHttpsOtaUrl   = Parameters::ID::kMinCustomId + 12;
constexpr uint16_t kHttpsUsername = Parameters::ID::kMinCustomId + 13;
constexpr uint16_t kHttpsPassword = Parameters::ID::kMinCustomId + 14;

// Flash binary encode buffer holds at most 2048 payload bytes.
constexpr size_t kMaxBinarySize        = 2048;
constexpr size_t kMaxServerAddressSize = 128;
constexpr size_t kMaxServerPortSize    = 5;
constexpr size_t kMaxClientIdSize      = 128;
constexpr size_t kMaxMqttUsernameSize  = 128;
constexpr size_t kMaxMqttPasswordSize  = 128;
constexpr size_t kMaxOtaUrlSize        = 256;
constexpr size_t kMaxHttpsUsernameSize = 139; // sl_http_client_credentials_t limit
constexpr size_t kMaxHttpsPasswordSize = 139;

bool IsCustomKey(uint16_t id)
{
    return (id >= Parameters::ID::kMinCustomId) && (id <= Parameters::ID::kMaxCustomId);
}

bool IsKnownCustomId(uint16_t id)
{
    switch (id)
    {
    case kMqttRootCa:
    case kMqttServerAddress:
    case kMqttServerPort:
    case kMqttClientId:
    case kMqttUsername:
    case kMqttPassword:
    case kMqttClientKey:
    case kMqttClientCert:
    case kHttpsRootCa:
    case kHttpsOtaUrl:
    case kHttpsUsername:
    case kHttpsPassword:
        return true;
    default:
        return false;
    }
}

size_t MaxSizeForId(uint16_t id)
{
    switch (id)
    {
    case kMqttRootCa:
    case kMqttClientKey:
    case kMqttClientCert:
    case kHttpsRootCa:
        return kMaxBinarySize;
    case kMqttServerAddress:
        return kMaxServerAddressSize;
    case kMqttServerPort:
        return kMaxServerPortSize;
    case kMqttClientId:
        return kMaxClientIdSize;
    case kMqttUsername:
        return kMaxMqttUsernameSize;
    case kMqttPassword:
        return kMaxMqttPasswordSize;
    case kHttpsOtaUrl:
        return kMaxOtaUrlSize;
    case kHttpsUsername:
        return kMaxHttpsUsernameSize;
    case kHttpsPassword:
        return kMaxHttpsPasswordSize;
    default:
        return 0;
    }
}

CHIP_ERROR MapNotFound(CHIP_ERROR err)
{
    return (err == CHIP_DEVICE_ERROR_CONFIG_NOT_FOUND) ? CHIP_ERROR_NOT_FOUND : err;
}

CHIP_ERROR ReadBinary(uint16_t id, uint8_t * buf, size_t buf_size, size_t & out_size)
{
    out_size = 0;
    return MapNotFound(Flash::Get(id, buf, buf_size, out_size));
}

#if defined(SLI_SI91X_MCU_INTERFACE) && SLI_SI91X_MCU_INTERFACE
CHIP_ERROR MapSlStatus(sl_status_t status)
{
    switch (status)
    {
    case SL_STATUS_OK:
        return CHIP_NO_ERROR;
    case SL_STATUS_INVALID_PARAMETER:
        return CHIP_ERROR_INVALID_ARGUMENT;
    case SL_STATUS_NO_MORE_RESOURCE:
    case SL_STATUS_ALLOCATION_FAILED:
        return CHIP_ERROR_NO_MEMORY;
    default:
        return CHIP_ERROR_INTERNAL;
    }
}

// Staging buffers for TLS/net credential APIs (valid until the next staging read).
uint8_t sCaBuf[kMaxBinarySize];
uint8_t sCertBuf[kMaxBinarySize];
uint8_t sKeyBuf[kMaxBinarySize];
uint8_t sUserBuf[kMaxHttpsUsernameSize];
uint8_t sPassBuf[kMaxHttpsPasswordSize];
size_t sCaLen   = 0;
size_t sCertLen = 0;
size_t sKeyLen  = 0;
size_t sUserLen = 0;
size_t sPassLen = 0;
#endif

} // namespace

CHIP_ERROR CustomStorage::Set(uint16_t id, const uint8_t * value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    VerifyOrReturnError(nullptr != value, CHIP_ERROR_INVALID_ARGUMENT);
    return Flash::Set(id, *value);
}

CHIP_ERROR CustomStorage::Get(uint16_t id, uint8_t & value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    return MapNotFound(Flash::Get(id, value));
}

CHIP_ERROR CustomStorage::Set(uint16_t id, const uint16_t * value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    VerifyOrReturnError(nullptr != value, CHIP_ERROR_INVALID_ARGUMENT);
    return Flash::Set(id, *value);
}

CHIP_ERROR CustomStorage::Get(uint16_t id, uint16_t & value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    return MapNotFound(Flash::Get(id, value));
}

CHIP_ERROR CustomStorage::Set(uint16_t id, const uint32_t * value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    VerifyOrReturnError(nullptr != value, CHIP_ERROR_INVALID_ARGUMENT);
    return Flash::Set(id, *value);
}

CHIP_ERROR CustomStorage::Get(uint16_t id, uint32_t & value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    return MapNotFound(Flash::Get(id, value));
}

CHIP_ERROR CustomStorage::Set(uint16_t id, const uint64_t * value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    VerifyOrReturnError(nullptr != value, CHIP_ERROR_INVALID_ARGUMENT);
    return Flash::Set(id, reinterpret_cast<const uint8_t *>(value), sizeof(uint64_t));
}

CHIP_ERROR CustomStorage::Get(uint16_t id, uint64_t & value)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(!IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);
    size_t size = 0;
    ReturnErrorOnFailure(MapNotFound(Flash::Get(id, reinterpret_cast<uint8_t *>(&value), sizeof(value), size)));
    VerifyOrReturnError(size == sizeof(value), CHIP_ERROR_INVALID_ARGUMENT);
    return CHIP_NO_ERROR;
}

CHIP_ERROR CustomStorage::Set(uint16_t id, const uint8_t * value, size_t size)
{
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);

    const size_t max_size = MaxSizeForId(id);
    VerifyOrReturnError(size <= max_size, CHIP_ERROR_INVALID_ARGUMENT);

    return Flash::Set(id, value, size);
}

CHIP_ERROR CustomStorage::Get(uint16_t id, uint8_t * value, size_t max_size, size_t & size)
{
    VerifyOrReturnError((nullptr != value) && (max_size > 0), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(IsCustomKey(id), CHIP_ERROR_INVALID_ARGUMENT);
    VerifyOrReturnError(IsKnownCustomId(id), CHIP_ERROR_UNKNOWN_RESOURCE_ID);

    // Raw private key must not leave the device over the provisioning protocol.
    if (id == kMqttClientKey)
    {
        return CHIP_ERROR_ACCESS_DENIED;
    }

    return MapNotFound(Flash::Get(id, value, max_size, size));
}

#if defined(SLI_SI91X_MCU_INTERFACE) && SLI_SI91X_MCU_INTERFACE

#if defined(MQTT_TLS_ENABLE) && MQTT_TLS_ENABLE
CHIP_ERROR SetMqttTlsContext(CustomStorage & storage, mqtt_tls_context_t * context)
{
    VerifyOrReturnError(nullptr != context, CHIP_ERROR_INVALID_ARGUMENT);
    (void) storage;

    ReturnErrorOnFailure(ReadBinary(kMqttRootCa, sCaBuf, sizeof(sCaBuf), sCaLen));
    VerifyOrReturnError(sCaLen > 0, CHIP_ERROR_NOT_FOUND);

    CHIP_ERROR cert_err = ReadBinary(kMqttClientCert, sCertBuf, sizeof(sCertBuf), sCertLen);
    CHIP_ERROR key_err  = ReadBinary(kMqttClientKey, sKeyBuf, sizeof(sKeyBuf), sKeyLen);

    const bool has_cert = (cert_err == CHIP_NO_ERROR) && (sCertLen > 0);
    const bool has_key  = (key_err == CHIP_NO_ERROR) && (sKeyLen > 0);
    // Same rule as the MQTT client: both client cert and key, or neither.
    VerifyOrReturnError(has_cert == has_key, CHIP_ERROR_INVALID_ARGUMENT);
    if (cert_err != CHIP_NO_ERROR && cert_err != CHIP_ERROR_NOT_FOUND)
    {
        return cert_err;
    }
    if (key_err != CHIP_NO_ERROR && key_err != CHIP_ERROR_NOT_FOUND)
    {
        return key_err;
    }

    context->cert_ctx.cacert          = sCaBuf;
    context->cert_ctx.cacert_len      = sCaLen;
    context->cert_ctx.client_cert     = has_cert ? sCertBuf : nullptr;
    context->cert_ctx.client_cert_len = has_cert ? sCertLen : 0;
    context->cert_ctx.client_key      = has_key ? sKeyBuf : nullptr;
    context->cert_ctx.client_key_len  = has_key ? sKeyLen : 0;

    return CHIP_NO_ERROR;
}
#endif // MQTT_TLS_ENABLE

CHIP_ERROR SetHttpsNetCredentials(CustomStorage & storage)
{
    (void) storage;

    ReturnErrorOnFailure(ReadBinary(kHttpsRootCa, sCaBuf, sizeof(sCaBuf), sCaLen));
    VerifyOrReturnError(sCaLen > 0, CHIP_ERROR_NOT_FOUND);

    sl_status_t status = sl_net_set_credential(static_cast<sl_net_credential_id_t>(SL_NET_HTTP_CLIENT_CREDENTIAL_ID(0)), SL_NET_HTTP_CLIENT_CREDENTIAL, sCaBuf,
                                               static_cast<uint32_t>(sCaLen));
    ReturnErrorOnFailure(MapSlStatus(status));

    CHIP_ERROR user_err = ReadBinary(kHttpsUsername, sUserBuf, sizeof(sUserBuf), sUserLen);
    CHIP_ERROR pass_err = ReadBinary(kHttpsPassword, sPassBuf, sizeof(sPassBuf), sPassLen);

    const bool has_user = (user_err == CHIP_NO_ERROR) && (sUserLen > 0);
    const bool has_pass = (pass_err == CHIP_NO_ERROR) && (sPassLen > 0);
    if (!has_user && !has_pass)
    {
        return CHIP_NO_ERROR;
    }
    VerifyOrReturnError(has_user && has_pass, CHIP_ERROR_INVALID_ARGUMENT);

    // Layout matches sl_http_client_credentials_t: username_length, password_length, then data[] = user||pass
    constexpr size_t kCredHeader = sizeof(uint16_t) + sizeof(uint16_t);
    uint8_t cred_buf[kCredHeader + kMaxHttpsUsernameSize + kMaxHttpsPasswordSize];
    uint16_t user_len = static_cast<uint16_t>(sUserLen);
    uint16_t pass_len = static_cast<uint16_t>(sPassLen);
    memcpy(cred_buf, &user_len, sizeof(user_len));
    memcpy(cred_buf + sizeof(user_len), &pass_len, sizeof(pass_len));
    memcpy(cred_buf + kCredHeader, sUserBuf, sUserLen);
    memcpy(cred_buf + kCredHeader + sUserLen, sPassBuf, sPassLen);

    const uint32_t cred_len = static_cast<uint32_t>(kCredHeader + sUserLen + sPassLen);
    status = sl_net_set_credential(SL_NET_HTTP_CLIENT_CREDENTIAL_START, SL_NET_HTTP_CLIENT_CREDENTIAL, cred_buf, cred_len);
    return MapSlStatus(status);
}

#endif // SLI_SI91X_MCU_INTERFACE

} // namespace Provision
} // namespace Silabs
} // namespace DeviceLayer
} // namespace chip
