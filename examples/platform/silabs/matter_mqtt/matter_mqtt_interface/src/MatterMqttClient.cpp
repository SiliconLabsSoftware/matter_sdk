/*
 *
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

#include "MatterMqttClient.h"

#include "sl_matter_mqtt_config.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <inttypes.h>

#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/ConnectivityManager.h>
#include <sl_cmsis_os2_common.h>

#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
#include <MatterMqttBridge.h>
#include <MatterMqttBridgeConfigImpl.h>
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE

namespace {

using chip::ByteSpan;
using chip::CharSpan;
using chip::DeviceLayer::ConnectivityMgr;
using chip::DeviceLayer::Silabs::MqttBroker;
using chip::DeviceLayer::Silabs::MqttClientConfig;
using chip::DeviceLayer::Silabs::Provision::CustomStorage;
using chip::DeviceLayer::Silabs::Provision::kMaxBinarySize;
using chip::DeviceLayer::Silabs::Provision::kMaxClientIdSize;
using chip::DeviceLayer::Silabs::Provision::kMaxMqttPasswordSize;
using chip::DeviceLayer::Silabs::Provision::kMaxMqttUsernameSize;
using chip::DeviceLayer::Silabs::Provision::kMaxServerAddressSize;
using chip::DeviceLayer::Silabs::Provision::kMqttClientCert;
using chip::DeviceLayer::Silabs::Provision::kMqttClientId;
using chip::DeviceLayer::Silabs::Provision::kMqttClientKey;
using chip::DeviceLayer::Silabs::Provision::kMqttPassword;
using chip::DeviceLayer::Silabs::Provision::kMqttRootCa;
using chip::DeviceLayer::Silabs::Provision::kMqttServerAddress;
using chip::DeviceLayer::Silabs::Provision::kMqttServerPort;
using chip::DeviceLayer::Silabs::Provision::kMqttTlsEnabled;
using chip::DeviceLayer::Silabs::Provision::kMqttUsername;

static_assert(UINT32_MAX / SL_MATTER_MQTT_RECONNECT_INTERVAL_MS >= (1u << SL_MATTER_MQTT_RECONNECT_MAX_BACKOFF),
              "MQTT reconnect backoff multiply will overflow uint32_t");

// Empty string -> 0 (unused); otherwise include the trailing NUL for PEM parsers.
size_t PemCredentialLen(const uint8_t * pem, size_t maxLen)
{
    const size_t len = strnlen(reinterpret_cast<const char *>(pem), (maxLen - 1)); // -1 to exclude the trailing NUL
    return len == 0 ? 0 : len + 1;                                                 // +1 to include the trailing NUL
}

#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
void MqttInboundDispatcher(CharSpan topic, ByteSpan payload, void * context);
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE

} // namespace

chip::DeviceLayer::Silabs::MqttClient MatterMqttClient::sMqttClient;
osTimerId_t MatterMqttClient::sReconnectTimer = nullptr;
uint8_t MatterMqttClient::sReconnectCount     = 0;

CHIP_ERROR MatterMqttClient::Init()
{
    if (sMqttClient.IsInitialized())
    {
        ChipLogProgress(DeviceLayer, "MatterMqttClient: already initialized");
        return Connect();
    }

    if (!sMqttClient.IsRunning())
    {
        ChipLogProgress(DeviceLayer, "MatterMqttClient: starting service");
        ReturnErrorOnFailure(sMqttClient.Start());
    }

    MqttClientConfig config = MqttClientConfig();
    CustomStorage customStorage;
    ReturnErrorOnFailure(LoadClientConfig(customStorage, config), CHIP_ERROR_INTERNAL);

    ChipLogProgress(DeviceLayer, "MatterMqttClient: initializing client");
    return sMqttClient.Init(config, OnInitDone);
}

CHIP_ERROR MatterMqttClient::Connect()
{
    MqttBroker broker = MqttBroker();
    CustomStorage customStorage;
    ReturnErrorOnFailure(LoadBrokerConfig(customStorage, broker), CHIP_ERROR_INTERNAL);

    ChipLogProgress(DeviceLayer, "MatterMqttClient: connecting to %s:%u", broker.brokerEndpoint,
                    static_cast<unsigned>(broker.brokerPort));
    return sMqttClient.Connect(broker, OnConnectDone);
}

CHIP_ERROR MatterMqttClient::Disconnect()
{
    ResetReconnectState();

    ChipLogProgress(DeviceLayer, "MatterMqttClient: disconnecting");
    return sMqttClient.Disconnect(OnDisconnectDone);
}

CHIP_ERROR MatterMqttClient::EnsureReconnectTimer()
{
    VerifyOrReturnError(sReconnectTimer == nullptr, CHIP_NO_ERROR);

    sReconnectTimer = osTimerNew(RetryConnectHandler, osTimerOnce, nullptr, nullptr);
    VerifyOrReturnError(sReconnectTimer != nullptr, CHIP_ERROR_NO_MEMORY,
                        ChipLogError(DeviceLayer, "MatterMqttClient: reconnect timer create failed"));
    return CHIP_NO_ERROR;
}

void MatterMqttClient::ResetReconnectState()
{
    sReconnectCount = 0;
    if (sReconnectTimer != nullptr)
    {
        (void) osTimerStop(sReconnectTimer);
    }
}

void MatterMqttClient::ScheduleConnectRetry()
{
    const uint32_t delayMs = SL_MATTER_MQTT_RECONNECT_INTERVAL_MS * (1u << sReconnectCount);

    ChipLogProgress(DeviceLayer, "Next MQTT broker reconnect in %" PRIu32 " ms", delayMs);

    if (EnsureReconnectTimer() != CHIP_NO_ERROR)
    {
        return;
    }

    if (osTimerStart(sReconnectTimer, pdMS_TO_TICKS(delayMs)) != osOK)
    {
        ChipLogError(DeviceLayer, "MatterMqttClient: reconnect timer start failed");
        return;
    }

    sReconnectCount = static_cast<uint8_t>(
        std::min(static_cast<unsigned>(sReconnectCount + 1), static_cast<unsigned>(SL_MATTER_MQTT_RECONNECT_MAX_BACKOFF)));
}

void MatterMqttClient::OnInitDone(CHIP_ERROR result, void * /* context */)
{
    ChipLogDetail(DeviceLayer, "MatterMqttClient: OnInitDone: %" CHIP_ERROR_FORMAT, result.Format());
    VerifyOrReturn(result == CHIP_NO_ERROR);
    LogErrorOnFailure(Connect());
}

void MatterMqttClient::OnConnectDone(CHIP_ERROR result, void * /* context */)
{
    ChipLogDetail(DeviceLayer, "MatterMqttClient: OnConnectDone: %" CHIP_ERROR_FORMAT, result.Format());

    if (result == CHIP_NO_ERROR)
    {
        ResetReconnectState();
        sMqttClient.SetConnectionStatusCallback(OnConnectionStatusChange, nullptr);
#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
        sMqttClient.SetSubscriptionCallback(MqttInboundDispatcher, nullptr);
        LogErrorOnFailure(MatterMqttBridge::Init(sMqttClient, gPlatformMqttBridgeConfig));
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE
        return;
    }

    VerifyOrReturn(ConnectivityMgr().IsWiFiStationConnected(),
                   ChipLogProgress(DeviceLayer, "MatterMqttClient: skip reconnect; Wi-Fi down"));
    ScheduleConnectRetry();
}

void MatterMqttClient::OnConnectionStatusChange(CHIP_ERROR error, void * /* context */)
{
    ChipLogDetail(DeviceLayer, "MatterMqttClient: OnConnectionStatusChange: %" CHIP_ERROR_FORMAT, error.Format());
    if (error == CHIP_ERROR_TIMEOUT)
    {
#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
        MatterMqttBridge::Shutdown();
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE
        ChipLogError(DeviceLayer, "MatterMqttClient: connection timeout; scheduling reconnect");
        ScheduleConnectRetry();
    }
}

void MatterMqttClient::OnDisconnectDone(CHIP_ERROR result, void * /* context */)
{
    ChipLogDetail(DeviceLayer, "MatterMqttClient: OnDisconnectDone: %" CHIP_ERROR_FORMAT, result.Format());
#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
    MatterMqttBridge::Shutdown();
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE
}

void MatterMqttClient::RetryConnectHandler(void * /* argument */)
{
    VerifyOrReturn(ConnectivityMgr().IsWiFiStationConnected(),
                   ChipLogProgress(DeviceLayer, "MatterMqttClient: retry skipped; Wi-Fi down"));
    VerifyOrReturn(!sMqttClient.IsConnected(), ChipLogProgress(DeviceLayer, "MatterMqttClient: already connected"));
    LogErrorOnFailure(Connect());
}

#if defined(SL_MATTER_ENABLE_MQTT_BRIDGE) && SL_MATTER_ENABLE_MQTT_BRIDGE
namespace {

// Bridge first; log only when DispatchInbound returns false (non-command topic or pre-subscribe).
// Command topics are consumed (accepted or rejected with a logged reason).
void MqttInboundDispatcher(CharSpan topic, ByteSpan payload, void * context)
{
    bool status = MatterMqttBridge::DispatchInbound(topic, payload);
    VerifyOrReturn(status, ChipLogDetail(DeviceLayer, "MqttInboundDispatcher: topic %s not handled by bridge", topic.data()));
}

} // namespace
#endif // SL_MATTER_ENABLE_MQTT_BRIDGE

CHIP_ERROR MatterMqttClient::LoadClientConfig(CustomStorage & storage, chip::DeviceLayer::Silabs::MqttClientConfig & config)
{
    CHIP_ERROR err = CHIP_NO_ERROR;
    size_t size    = 0;

    // default values

    // compile time values

    // compile time default values with override by stored in custom storage
    uint8_t tls_enabled = SL_MATTER_MQTT_TLS_ENABLED;
    err                 = storage.Get(kMqttTlsEnabled, tls_enabled);
#if defined(SL_MATTER_MQTT_TLS_ENABLED)
    err == CHIP_ERROR_NOT_FOUND ? err = CHIP_NO_ERROR : err;
#endif // SL_MATTER_MQTT_TLS_ENABLED
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    config.useTls = (tls_enabled != 0);

    err = storage.Get(kMqttClientId, reinterpret_cast<uint8_t *>(sClientId), kMaxClientIdSize, size);
#if defined(SL_MATTER_MQTT_CLIENT_ID)
    if (err == CHIP_ERROR_NOT_FOUND)
    {
        memcpy(sClientId, SL_MATTER_MQTT_CLIENT_ID, sizeof(SL_MATTER_MQTT_CLIENT_ID));
        err = CHIP_NO_ERROR;
    }
#endif // SL_MATTER_MQTT_CLIENT_ID
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    size            = strnlen(sClientId, kMaxClientIdSize);
    config.clientId = sClientId;

    err = storage.Get(kMqttUsername, reinterpret_cast<uint8_t *>(sUsername), kMaxMqttUsernameSize, size);
#if defined(SL_MATTER_MQTT_CLIENT_USERNAME)
    if (err == CHIP_ERROR_NOT_FOUND)
    {
        memcpy(sUsername, SL_MATTER_MQTT_CLIENT_USERNAME, sizeof(SL_MATTER_MQTT_CLIENT_USERNAME));
        err = CHIP_NO_ERROR;
    }
#endif // SL_MATTER_MQTT_CLIENT_USERNAME
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    size            = strnlen(sUsername, kMaxMqttUsernameSize);
    config.username = sUsername;

    err = storage.Get(kMqttPassword, reinterpret_cast<uint8_t *>(sPassword), kMaxMqttPasswordSize, size);
#if defined(SL_MATTER_MQTT_CLIENT_PASSWORD)
    if (err == CHIP_ERROR_NOT_FOUND)
    {
        memcpy(sPassword, SL_MATTER_MQTT_CLIENT_PASSWORD, sizeof(SL_MATTER_MQTT_CLIENT_PASSWORD));
        err = CHIP_NO_ERROR;
    }
#endif // SL_MATTER_MQTT_CLIENT_PASSWORD
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    size            = strnlen(sPassword, kMaxMqttPasswordSize);
    config.password = sPassword;

    // load root ca certificate
    if (config.useTls)
    {
        err = storage.Get(kMqttRootCa, sCaCertificate, kMaxBinarySize, size);
#if defined(SL_MATTER_MQTT_TLS_CA_CERTIFICATE)
        if (err == CHIP_ERROR_NOT_FOUND)
        {
            memcpy(sCaCertificate, SL_MATTER_MQTT_TLS_CA_CERTIFICATE, sizeof(SL_MATTER_MQTT_TLS_CA_CERTIFICATE));
            err = CHIP_NO_ERROR;
        }
#endif // SL_MATTER_MQTT_TLS_CA_CERTIFICATE
        VerifyOrReturnError(err == CHIP_NO_ERROR, err);
        size                = PemCredentialLen(sCaCertificate, size);
        config.tlsCaCert    = sCaCertificate;
        config.tlsCaCertLen = size;

        // load client certificate
        err = storage.Get(kMqttClientCert, sClientCertificate, kMaxBinarySize, size);
#if defined(SL_MATTER_MQTT_TLS_CLIENT_CERTIFICATE)
        if (err == CHIP_ERROR_NOT_FOUND)
        {
            memcpy(sClientCertificate, SL_MATTER_MQTT_TLS_CLIENT_CERTIFICATE, sizeof(SL_MATTER_MQTT_TLS_CLIENT_CERTIFICATE));
            err = CHIP_NO_ERROR;
        }
#endif // SL_MATTER_MQTT_TLS_CLIENT_CERTIFICATE
        VerifyOrReturnError(err == CHIP_NO_ERROR, err);
        size                 = PemCredentialLen(sClientCertificate, size);
        config.clientCert    = sClientCertificate;
        config.clientCertLen = size;

        // load client key
        err = storage.Get(kMqttClientKey, sClientKey, kMaxBinarySize, size);
#if defined(SL_MATTER_MQTT_TLS_CLIENT_KEY)
        if (err == CHIP_ERROR_NOT_FOUND)
        {
            memcpy(sClientKey, SL_MATTER_MQTT_TLS_CLIENT_KEY, sizeof(SL_MATTER_MQTT_TLS_CLIENT_KEY));
            err = CHIP_NO_ERROR;
        }
#endif // SL_MATTER_MQTT_TLS_CLIENT_KEY
        VerifyOrReturnError(err == CHIP_NO_ERROR, err);
        size                = PemCredentialLen(sClientKey, size);
        config.clientKey    = sClientKey;
        config.clientKeyLen = size;
    }
    return err;
}

CHIP_ERROR MatterMqttClient::LoadBrokerConfig(CustomStorage & storage, chip::DeviceLayer::Silabs::MqttBroker & broker)
{
    CHIP_ERROR err = CHIP_NO_ERROR;
    size_t size    = 0;

    // default values

    // compile time values
    broker.clientPort  = SL_MATTER_MQTT_CLIENT_PORT;
    broker.tlsHostname = SL_MATTER_MQTT_TLS_HOSTNAME;

    // compile time default values with override by stored in custom storage
    err = storage.Get(kMqttServerAddress, reinterpret_cast<uint8_t *>(sBrokerEndpoint), kMaxServerAddressSize, size);
#if defined(SL_MATTER_MQTT_BROKER_ENDPOINT)
    if (err == CHIP_ERROR_NOT_FOUND)
    {
        memcpy(sBrokerEndpoint, SL_MATTER_MQTT_BROKER_ENDPOINT, size);
        err = CHIP_NO_ERROR;
    }
#endif // SL_MATTER_MQTT_BROKER_ENDPOINT
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    size                  = strnlen(sBrokerEndpoint, kMaxServerAddressSize);
    broker.brokerEndpoint = sBrokerEndpoint;

    err = storage.Get(kMqttServerPort, sBrokerPort);
#if defined(SL_MATTER_MQTT_BROKER_PORT)
    if (err == CHIP_ERROR_NOT_FOUND)
    {
        sBrokerPort = SL_MATTER_MQTT_BROKER_PORT;
        err         = CHIP_NO_ERROR;
    }
#endif // SL_MATTER_MQTT_BROKER_PORT
    VerifyOrReturnError(err == CHIP_NO_ERROR, err);
    broker.brokerPort = sBrokerPort;

    return err;
}
