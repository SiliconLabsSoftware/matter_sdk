/**
 * @file
 * @brief Matter abstraction layer for AWS.
 *******************************************************************************
 * # License
 * <b>Copyright 2020 Silicon Laboratories Inc.
 *www.silabs.com</b>
 *******************************************************************************
 *
 * The licensor of this software is Silicon
 *Laboratories Inc. Your use of this software is
 *governed by the terms of Silicon Labs Master
 *Software License Agreement (MSLA) available at
 * www.silabs.com/about-us/legal/master-software-license-agreement.
 *This software is distributed to you in Source Code
 *format and is governed by the sections of the MSLA
 *applicable to Source Code.
 *
 ******************************************************************************/

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"

#include <sl_cmsis_os2_common.h>

#include "silabs_utils.h"
#include <lib/core/CHIPError.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/ConnectivityManager.h>

#include "MatterAws.h"
#include "MatterAwsConfig.h"
#include "MatterAwsNvmCert.h"

#if defined(MATTER_AWS_USE_PAHO_NWP) && MATTER_AWS_USE_PAHO_NWP

extern "C" {
#include "MQTTClient.h"
#include "MatterAwsNwpTransport.h"
}

static_assert(UINT32_MAX / MATTER_AWS_RECONNECT_INTERVAL_MS >= (1u << MATTER_AWS_RECONNECT_MAX_BACKOFF),
              "Matter AWS reconnect backoff multiply will overflow uint32_t");

#ifndef MATTER_AWS_PAHO_TX_BUFFER_SIZE
#define MATTER_AWS_PAHO_TX_BUFFER_SIZE 1024
#endif
#ifndef MATTER_AWS_PAHO_RX_BUFFER_SIZE
#define MATTER_AWS_PAHO_RX_BUFFER_SIZE 1024
#endif
#ifndef MATTER_AWS_PAHO_COMMAND_TIMEOUT_MS
#define MATTER_AWS_PAHO_COMMAND_TIMEOUT_MS 20000u
#endif
#ifndef MATTER_AWS_PAHO_YIELD_TIMEOUT_MS
#define MATTER_AWS_PAHO_YIELD_TIMEOUT_MS 1000
#endif
#ifndef MATTER_AWS_PAHO_DEFAULT_KEEPALIVE_SEC
#define MATTER_AWS_PAHO_DEFAULT_KEEPALIVE_SEC 60
#endif

enum class MatterAwsMqttOp : uint8_t
{
    Publish,
    Subscribe,
    Unsubscribe,
    Stop,
};

/* Lean queue entry for MQTT ops. */
struct MatterAwsMqttRequest
{
    MatterAwsMqttOp op       = MatterAwsMqttOp::Publish;
    uint8_t qos              = 0;
    bool ownsSlot            = false; // topic/payload point into sMqttSlots
    const char * topic       = nullptr;
    const void * payload     = nullptr;
    uint32_t payloadLen      = 0;
    matterAws_op_cb_t doneCb = nullptr; // optional; invoked on AWS task when op finishes
    void * doneCtx           = nullptr;
#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT
    callback_t otaSubCb = nullptr;
#endif
};

/* Optional sync wait for OTA APIs that need publish/sub result before returning (per-call, not shared). */
struct MatterAwsOpWaitCtx
{
    volatile bool done;
    volatile matterAws_err_t result;
};

/* Durable storage for async SendMsg copies. */
struct MatterAwsMqttSlot
{
    char topic[MATTER_AWS_PUB_TOPIC_MAX];
    char payload[MATTER_AWS_PUB_PAYLOAD_MAX];
};

static TaskHandle_t matterAwsTask = nullptr;

static Client sMqttClient;
static Network sNetwork;
static unsigned char sTxBuffer[MATTER_AWS_PAHO_TX_BUFFER_SIZE];
static unsigned char sRxBuffer[MATTER_AWS_PAHO_RX_BUFFER_SIZE];

static MatterAwsMqttSlot sMqttSlots[MATTER_AWS_MQTT_QUEUE_SIZE];
static bool sMqttSlotUsed[MATTER_AWS_MQTT_QUEUE_SIZE] = {};

static osMessageQueueId_t sMqttQueue = nullptr;
static osMessageQueue_t sMqttQueueStruct;
static uint8_t sMqttQueueBuffer[MATTER_AWS_MQTT_QUEUE_SIZE * sizeof(MatterAwsMqttRequest)];
static constexpr osMessageQueueAttr_t sMqttQueueAttr = { .cb_mem  = &sMqttQueueStruct,
                                                         .cb_size = osMessageQueueCbSize,
                                                         .mq_mem  = sMqttQueueBuffer,
                                                         .mq_size = sizeof(sMqttQueueBuffer) };

static matterAws_subscribe_cb gSubsCB                = nullptr;
static matterAws_incoming_data_cb_t gIncomingDataCb = nullptr;
static bool init_complete                           = false;
static volatile bool sEndLoop                       = false;

#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT
struct sub_cb_info sub_info;
#endif

static enum QoS ToPahoQos(uint8_t qos)
{
    switch (qos)
    {
    case 2:
        return QOS2;
    case 1:
        return QOS1;
    case 0:
    default:
        return QOS0;
    }
}

static void PahoMessageHandler(MessageData * md)
{
    if (gIncomingDataCb == nullptr)
    {
        ChipLogError(AppServer, "[MATTER_AWS] RX drop: no incoming data cb");
        return;
    }
    VerifyOrReturn(md != nullptr && md->message != nullptr && md->topicName != nullptr);

    const char * topic = nullptr;
    uint16_t topicLen  = 0;
    if (md->topicName->cstring != nullptr)
    {
        topic    = md->topicName->cstring;
        topicLen = static_cast<uint16_t>(strlen(topic));
    }
    else
    {
        topic    = md->topicName->lenstring.data;
        topicLen = static_cast<uint16_t>(md->topicName->lenstring.len);
    }

    const uint16_t payloadLen = static_cast<uint16_t>(md->message->payloadlen);
    ChipLogProgress(AppServer, "[MATTER_AWS] RX topic='%.*s' (%u) payload_len=%u", topicLen, topic, topicLen, payloadLen);
    if (payloadLen > 0 && md->message->payload != nullptr)
    {
        const uint16_t preview = payloadLen > 48 ? 48 : payloadLen;
        ChipLogProgress(AppServer, "[MATTER_AWS] RX payload='%.*s'", preview,
                        static_cast<const char *>(md->message->payload));
    }

    gIncomingDataCb(nullptr, topic, topicLen, static_cast<const uint8_t *>(md->message->payload), payloadLen, 0);
}

static int MatterAwsAllocMqttSlot(const char * topic, const char * payload)
{
    const size_t topicLen   = strlen(topic);
    const size_t payloadLen = strlen(payload);
    if (topicLen >= MATTER_AWS_PUB_TOPIC_MAX || payloadLen >= MATTER_AWS_PUB_PAYLOAD_MAX)
    {
        return -1;
    }

    taskENTER_CRITICAL();
    int slot = -1;
    for (int i = 0; i < MATTER_AWS_MQTT_QUEUE_SIZE; ++i)
    {
        if (!sMqttSlotUsed[i])
        {
            sMqttSlotUsed[i] = true;
            slot             = i;
            break;
        }
    }
    taskEXIT_CRITICAL();

    if (slot < 0)
    {
        return -1;
    }

    memcpy(sMqttSlots[slot].topic, topic, topicLen);
    sMqttSlots[slot].topic[topicLen] = '\0';
    memcpy(sMqttSlots[slot].payload, payload, payloadLen);
    sMqttSlots[slot].payload[payloadLen] = '\0';
    return slot;
}

static void MatterAwsFreeMqttSlot(const char * topic)
{
    taskENTER_CRITICAL();
    for (int i = 0; i < MATTER_AWS_MQTT_QUEUE_SIZE; ++i)
    {
        if (sMqttSlotUsed[i] && sMqttSlots[i].topic == topic)
        {
            sMqttSlotUsed[i] = false;
            break;
        }
    }
    taskEXIT_CRITICAL();
}

static void MatterAwsCompleteOp(const MatterAwsMqttRequest & req, matterAws_err_t result)
{
    if (req.ownsSlot && req.topic != nullptr)
    {
        MatterAwsFreeMqttSlot(req.topic);
    }
    // Completion on the AWS task, per-request callback.
    if (req.doneCb != nullptr)
    {
        req.doneCb(result, req.doneCtx);
    }
}

static void MatterAwsOpWaitCb(matterAws_err_t result, void * context)
{
    auto * waitCtx = static_cast<MatterAwsOpWaitCtx *>(context);
    if (waitCtx == nullptr)
    {
        return;
    }
    waitCtx->result = result;
    waitCtx->done   = true;
}

static void MatterAwsFlushMqttQueue(matterAws_err_t flushResult)
{
    if (sMqttQueue == nullptr)
    {
        return;
    }

    MatterAwsMqttRequest req;
    while (osMessageQueueGet(sMqttQueue, &req, nullptr, 0) == osOK)
    {
        MatterAwsCompleteOp(req, flushResult);
    }
}

#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT
static void OtaPahoMessageHandler(MessageData * md);
#endif

static matterAws_err_t MatterAwsDoPublish(const char * topic, const void * payload, uint32_t payloadLen, uint8_t qos)
{
    if (topic == nullptr || (payload == nullptr && payloadLen > 0))
    {
        return MATTER_AWS_ERR_INVAL;
    }
    if (!init_complete)
    {
        return MATTER_AWS_ERR_CONN;
    }

    MQTTMessage mqttMessage = {};
    mqttMessage.qos         = ToPahoQos(qos);
    mqttMessage.retained    = 0;
    mqttMessage.payload     = const_cast<void *>(payload);
    mqttMessage.payloadlen  = payloadLen;

    const int pubRc = MQTTPublish(&sMqttClient, topic, &mqttMessage);
    if (pubRc != SUCCESS)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MQTTPublish failed rc=%d topic='%s' len=%lu", pubRc, topic,
                     static_cast<unsigned long>(payloadLen));
        return MATTER_AWS_ERR_PUBLISH;
    }
    ChipLogProgress(AppServer, "[MATTER_AWS] MQTTPublish ok topic='%s' len=%lu", topic,
                    static_cast<unsigned long>(payloadLen));
    return MATTER_AWS_OK;
}

// Drop MQTT/NWP session only (no queue flush). Runs on AWS task.
static void MatterAwsSessionDisconnect()
{
    init_complete = false;
    if (sMqttClient.isconnected)
    {
        (void) MQTTDisconnect(&sMqttClient);
    }
    for (int i = 0; i < MAX_MESSAGE_HANDLERS; ++i)
    {
        // MQTTDisconnect frees malloc'd topic filters; clear slots for the next session.
        sMqttClient.messageHandlers[i].topicFilter = nullptr;
        sMqttClient.messageHandlers[i].fp          = nullptr;
    }
    MatterAwsNwp_NetworkDisconnect(&sNetwork);
    gIncomingDataCb = nullptr;
}

// Cancel pending ops then disconnect (task exit / failed connect paths).
static void MatterAwsSessionTeardown()
{
    MatterAwsFlushMqttQueue(MATTER_AWS_ERR_CONN);
    MatterAwsSessionDisconnect();
}

static matterAws_err_t MatterAwsProcessMqttRequest(const MatterAwsMqttRequest & req)
{
    switch (req.op)
    {
    case MatterAwsMqttOp::Publish:
        return MatterAwsDoPublish(req.topic, req.payload, req.payloadLen, req.qos);

    case MatterAwsMqttOp::Subscribe: {
        if (req.topic == nullptr)
        {
            return MATTER_AWS_ERR_INVAL;
        }
        if (!init_complete)
        {
            return MATTER_AWS_ERR_CONN;
        }
#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT
        if (req.otaSubCb != nullptr)
        {
            sub_info.sub_topic = const_cast<char *>(req.topic);
            sub_info.cb        = req.otaSubCb;
            if (MQTTSubscribe(&sMqttClient, const_cast<char *>(req.topic), ToPahoQos(req.qos), OtaPahoMessageHandler) !=
                SUCCESS)
            {
                return MATTER_AWS_ERR_FAIL;
            }
            return MATTER_AWS_OK;
        }
#endif
        return MATTER_AWS_ERR_INVAL;
    }

    case MatterAwsMqttOp::Unsubscribe:
        if (req.topic == nullptr)
        {
            return MATTER_AWS_ERR_INVAL;
        }
        if (!init_complete)
        {
            return MATTER_AWS_ERR_CONN;
        }
        if (MQTTUnsubscribe(&sMqttClient, req.topic) != SUCCESS)
        {
            return MATTER_AWS_ERR_FAIL;
        }
        return MATTER_AWS_OK;

    case MatterAwsMqttOp::Stop:
        // Cancel still-queued ops, then drop the session.
        MatterAwsFlushMqttQueue(MATTER_AWS_ERR_CONN);
        MatterAwsSessionDisconnect();
        sEndLoop = true;
        return MATTER_AWS_OK;

    default:
        return MATTER_AWS_ERR_INVAL;
    }
}

static void MatterAwsBackoffWait(uint8_t & retryCount)
{
    const uint8_t shift     = (retryCount > MATTER_AWS_RECONNECT_MAX_BACKOFF) ? MATTER_AWS_RECONNECT_MAX_BACKOFF : retryCount;
    const uint32_t delayMs  = static_cast<uint32_t>(MATTER_AWS_RECONNECT_INTERVAL_MS) * (1u << shift);
    ChipLogProgress(AppServer, "[MATTER_AWS] reconnect backoff %lu ms (retry=%u)", static_cast<unsigned long>(delayMs),
                    static_cast<unsigned>(retryCount));
    retryCount = static_cast<uint8_t>(
        (retryCount < MATTER_AWS_RECONNECT_MAX_BACKOFF) ? (retryCount + 1u) : MATTER_AWS_RECONNECT_MAX_BACKOFF);
    vTaskDelay(pdMS_TO_TICKS(delayMs));
}

// Runs on MatterAwsTaskFn only. Always drain while the task is alive.
// Publish/Sub while disconnected fail inside Process* with CONN + doneCb — not left orphaned.
static void MatterAwsDrainMqttQueue()
{
    if (sMqttQueue == nullptr)
    {
        return;
    }

    MatterAwsMqttRequest req;
    while (osMessageQueueGet(sMqttQueue, &req, nullptr, 0) == osOK)
    {
        const matterAws_err_t rc = MatterAwsProcessMqttRequest(req);
        if (rc != MATTER_AWS_OK && req.op != MatterAwsMqttOp::Stop)
        {
            ChipLogError(AppServer, "[MATTER_AWS] queued op=%u failed err=%d topic='%s'", static_cast<unsigned>(req.op),
                         static_cast<int>(rc), req.topic != nullptr ? req.topic : "(null)");
        }
        MatterAwsCompleteOp(req, rc);
        if (req.op == MatterAwsMqttOp::Stop)
        {
            // Stop cancelled the rest of the queue; do not keep Get'ing after flush.
            break;
        }
    }
}

static matterAws_err_t MatterAwsPostMqttRequest(const MatterAwsMqttRequest & req)
{
    // Gate on the service task, not init_complete — lifecycle ops and publishes share one
    // queue; disconnected pubs fail when drained.
    if (sMqttQueue == nullptr || matterAwsTask == nullptr)
    {
        return MATTER_AWS_ERR_CONN;
    }

    // Async enqueue only. Completion via req.doneCb on AWS task.
    if (osMessageQueuePut(sMqttQueue, &req, osPriorityNormal, 0) != osOK)
    {
        return MATTER_AWS_ERR_MEM;
    }
    return MATTER_AWS_OK;
}

// Blocks the caller until doneCb runs — uses a per-call wait ctx, not a shared semaphore.
static matterAws_err_t MatterAwsPostMqttRequestAndWait(MatterAwsMqttRequest & req)
{
    MatterAwsOpWaitCtx waitCtx = {};
    waitCtx.done               = false;
    waitCtx.result             = MATTER_AWS_OK;
    req.doneCb                 = MatterAwsOpWaitCb;
    req.doneCtx                = &waitCtx;

    const matterAws_err_t postRc = MatterAwsPostMqttRequest(req);
    if (postRc != MATTER_AWS_OK)
    {
        return postRc;
    }

    while (!waitCtx.done)
    {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return waitCtx.result;
}

static void MatterAwsTaskFn(void * args)
{
    gSubsCB       = reinterpret_cast<matterAws_subscribe_cb>(args);
    sEndLoop      = false;
    init_complete = false;
    // Drop anything left from a previous task lifetime (stale Stop/pubs).
    MatterAwsFlushMqttQueue(MATTER_AWS_ERR_CONN);

    char ca_cert_buf[MATTER_AWS_CA_CERT_LENGTH] = { 0 };
    char cert_buf[MATTER_AWS_DEV_CERT_LENGTH]   = { 0 };
    char key_buf[MATTER_AWS_DEV_KEY_LENGTH]     = { 0 };
    char hostname[MATTER_AWS_HOSTNAME_LENGTH]   = { 0 };
    char clientID[MATTER_AWS_CLIENTID_LENGTH]   = { 0 };
    size_t ca_cert_length                       = 0;
    size_t cert_length                          = 0;
    size_t key_length                           = 0;
    size_t hostname_length                      = 0;
    size_t client_id_length                     = 0;
    uint8_t retryCount                          = 0;

    VerifyOrExit(MatterAwsGetHostname(hostname, MATTER_AWS_HOSTNAME_LENGTH, &hostname_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch hostname"));
    VerifyOrExit(MatterAwsGetCACertificate(ca_cert_buf, MATTER_AWS_CA_CERT_LENGTH, &ca_cert_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch CA certificate"));
    VerifyOrExit(MatterAwsGetDeviceCertificate(cert_buf, MATTER_AWS_DEV_CERT_LENGTH, &cert_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch device certificate"));
    VerifyOrExit(MatterAwsGetDevicePrivKey(key_buf, MATTER_AWS_DEV_KEY_LENGTH, &key_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch device key"));
    VerifyOrExit(MatterAwsGetClientId(clientID, MATTER_AWS_CLIENTID_LENGTH, &client_id_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch client ID"));

    if (ca_cert_length > 1 && cert_length > 1 && key_length > 1)
    {
        const int sslRc =
            MatterAwsNwp_SSLConfigure(reinterpret_cast<const uint8_t *>(ca_cert_buf), ca_cert_length,
                                      reinterpret_cast<const uint8_t *>(key_buf), key_length, nullptr, 0,
                                      reinterpret_cast<const uint8_t *>(cert_buf), cert_length);
        VerifyOrExit(sslRc == SL_NETWORK_SUCCESS, ChipLogError(AppServer, "[MATTER_AWS] SSLConfigure failed: %d", sslRc));
    }

    // Connect / yield / reconnect with exponential backoff 
    while (!sEndLoop)
    {
        // While disconnected, still drain so Stop/Publish get doneCb (no orphaned waiters).
        MatterAwsDrainMqttQueue();
        if (sEndLoop)
        {
            break;
        }

        if (!chip::DeviceLayer::ConnectivityMgr().IsWiFiStationConnected())
        {
            ChipLogProgress(AppServer, "[MATTER_AWS] reconnect skipped; Wi-Fi down");
            MatterAwsBackoffWait(retryCount);
            continue;
        }

        // Re-install Network callbacks each attempt (disconnect clears the socket).
        if (MatterAwsNwp_NetworkInit(&sNetwork) != SL_NETWORK_SUCCESS)
        {
            ChipLogError(AppServer, "[MATTER_AWS] NetworkInit failed on retry");
            MatterAwsBackoffWait(retryCount);
            continue;
        }

        const int netRc = MatterAwsNwp_NetworkConnect(&sNetwork, hostname, hostname_length, MATTER_AWS_SERVER_PORT, 0, true);
        if (netRc != SL_NETWORK_SUCCESS)
        {
            ChipLogError(AppServer, "[MATTER_AWS] NetworkConnect failed: %d", netRc);
            MatterAwsNwp_NetworkDisconnect(&sNetwork);
            MatterAwsBackoffWait(retryCount);
            continue;
        }

        memset(&sMqttClient, 0, sizeof(sMqttClient));
        memset(sTxBuffer, 0, sizeof(sTxBuffer));
        memset(sRxBuffer, 0, sizeof(sRxBuffer));
        MQTTClient(&sMqttClient, &sNetwork, MATTER_AWS_PAHO_COMMAND_TIMEOUT_MS, sTxBuffer, sizeof(sTxBuffer), sRxBuffer,
                   sizeof(sRxBuffer));

        MQTTPacket_connectData connectData = MQTTPacket_connectData_initializer;
        connectData.MQTTVersion            = 4;
        connectData.clientID.cstring       = clientID;
#if MATTER_AWS_CLIENT_USER
        connectData.username.cstring = MATTER_AWS_CLIENT_USER;
#endif
#if MATTER_AWS_CLIENT_PASS
        connectData.password.cstring = MATTER_AWS_CLIENT_PASS;
#endif
        connectData.keepAliveInterval =
            (MATTER_AWS_KEEP_ALIVE > 0) ? MATTER_AWS_KEEP_ALIVE : MATTER_AWS_PAHO_DEFAULT_KEEPALIVE_SEC;
        connectData.cleansession = 1;

        const int mqttRc = MQTTConnect(&sMqttClient, &connectData);
        if (mqttRc != SUCCESS)
        {
            ChipLogError(AppServer, "[MATTER_AWS] MQTTConnect failed: %d", mqttRc);
            MatterAwsSessionTeardown();
            MatterAwsBackoffWait(retryCount);
            continue;
        }

        retryCount    = 0;
        init_complete = true;
        ChipLogProgress(AppServer, "[MATTER_AWS] MQTT connected (Paho / NWP)");

        if (gSubsCB != nullptr)
        {
            ChipLogProgress(AppServer, "[MATTER_AWS] invoking subscribeCB on AWS task (before Yield)");
            gSubsCB();
        }
        else
        {
            ChipLogError(AppServer, "[MATTER_AWS] subscribeCB is null; command topic will not be subscribed");
        }

        ChipLogProgress(AppServer, "[MATTER_AWS] entering MQTTYield loop");
        while (!sEndLoop)
        {
            // All MQTT ops on this task (Paho is not thread-safe); drain then Yield when idle.
            MatterAwsDrainMqttQueue();

            const int yieldRc = MQTTYield(&sMqttClient, MATTER_AWS_PAHO_YIELD_TIMEOUT_MS);
            if (yieldRc != SUCCESS)
            {
                ChipLogError(AppServer, "[MATTER_AWS] MQTTYield failed: %d (isconnected=%d)", yieldRc,
                             sMqttClient.isconnected);
                break;
            }
        }

        MatterAwsSessionTeardown();
        if (!sEndLoop)
        {
            ChipLogProgress(AppServer, "[MATTER_AWS] session ended; scheduling reconnect");
            MatterAwsBackoffWait(retryCount);
        }
    }

exit:
    // Stop accepting new Posts before final cancel.
    matterAwsTask = nullptr;
    MatterAwsSessionTeardown();
    vTaskDelete(nullptr);
}

matterAws_err_t MatterAwsMqttSubscribe(const char * topic, uint8_t qos, matterAws_incoming_data_cb_t data_cb)
{
    if (topic == nullptr)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MQTTSubscribe: null topic");
        return MATTER_AWS_ERR_INVAL;
    }
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MQTTSubscribe: init_complete=0 (not connected yet)");
        return MATTER_AWS_ERR_CONN;
    }

    ChipLogProgress(AppServer, "[MATTER_AWS] MQTTSubscribe topic='%s' qos=%u isconnected=%d handlers=%d", topic, qos,
                    sMqttClient.isconnected, MAX_MESSAGE_HANDLERS);
    gIncomingDataCb  = data_cb;
    const int status = MQTTSubscribe(&sMqttClient, const_cast<char *>(topic), ToPahoQos(qos), PahoMessageHandler);
    if (status != SUCCESS)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MQTTSubscribe failed: %d", status);
        return MATTER_AWS_ERR_FAIL;
    }
    ChipLogProgress(AppServer, "[MATTER_AWS] subscribed to %s (handler registered, cb=%p)", topic,
                    reinterpret_cast<const void *>(data_cb));
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsMqttPublish(const char * topic, const char * payload)
{
    if (topic == nullptr || payload == nullptr)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MqttPublish invalid topic/payload");
        return MATTER_AWS_ERR_INVAL;
    }
    return MatterAwsDoPublish(topic, payload, static_cast<uint32_t>(strlen(payload)), MQTT_QOS_0);
}

matterAws_err_t MatterAwsInit(matterAws_subscribe_cb subs_cb)
{
    VerifyOrReturnError(matterAwsTask == nullptr, MATTER_AWS_OK);

    if (sMqttQueue == nullptr)
    {
        sMqttQueue = osMessageQueueNew(MATTER_AWS_MQTT_QUEUE_SIZE, sizeof(MatterAwsMqttRequest), &sMqttQueueAttr);
        if (sMqttQueue == nullptr)
        {
            ChipLogError(AppServer, "[MATTER_AWS] failed to create MQTT op queue");
            return MATTER_AWS_ERR_MEM;
        }
    }

    if ((pdPASS != xTaskCreate(MatterAwsTaskFn, MATTER_AWS_TASK_NAME, MATTER_AWS_TASK_STACK_SIZE, (void *) subs_cb,
                               static_cast<UBaseType_t>(MATTER_AWS_TASK_PRIORITY), &matterAwsTask)) ||
        !matterAwsTask)
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to create task");
        return MATTER_AWS_ERR_MEM;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsSendMsg(const char * subject, const char * content)
{
    ChipLogProgress(AppServer, "[MATTER_AWS] SendMsg queue topic='%s' payload='%s' init_complete=%d",
                    subject != nullptr ? subject : "(null)", content != nullptr ? content : "(null)", init_complete ? 1 : 0);

    if (subject == nullptr || content == nullptr)
    {
        ChipLogError(AppServer, "[MATTER_AWS] SendMsg invalid subject/content");
        return MATTER_AWS_ERR_INVAL;
    }

    const int slot = MatterAwsAllocMqttSlot(subject, content);
    if (slot < 0)
    {
        ChipLogError(AppServer, "[MATTER_AWS] SendMsg no slot or too long topic='%s'", subject);
        return MATTER_AWS_ERR_MEM;
    }

    MatterAwsMqttRequest req = {};
    req.op                   = MatterAwsMqttOp::Publish;
    req.qos                  = MQTT_QOS_0;
    req.ownsSlot             = true;
    req.topic                = sMqttSlots[slot].topic;
    req.payload              = sMqttSlots[slot].payload;
    req.payloadLen           = static_cast<uint32_t>(strlen(sMqttSlots[slot].payload));
    req.doneCb               = nullptr;
    req.doneCtx              = nullptr;

    const matterAws_err_t postRc = MatterAwsPostMqttRequest(req);
    if (postRc != MATTER_AWS_OK)
    {
        MatterAwsFreeMqttSlot(req.topic);
        ChipLogError(AppServer, "[MATTER_AWS] SendMsg queue failed err=%d topic='%s'", static_cast<int>(postRc), subject);
    }
    return postRc;
}

#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT

int MatterAwsInitStatus()
{
    return init_complete ? 1 : 0;
}

static void OtaPahoMessageHandler(MessageData * md)
{
    VerifyOrReturn(sub_info.cb != nullptr);
    VerifyOrReturn(md != nullptr && md->message != nullptr && md->topicName != nullptr);

    const char * topic = nullptr;
    uint16_t topicLen  = 0;
    if (md->topicName->cstring != nullptr)
    {
        topic    = md->topicName->cstring;
        topicLen = static_cast<uint16_t>(strlen(topic));
    }
    else
    {
        topic    = md->topicName->lenstring.data;
        topicLen = static_cast<uint16_t>(md->topicName->lenstring.len);
    }

    sub_info.cb(topic, topicLen, md->message->payload, static_cast<uint16_t>(md->message->payloadlen));
}

matterAws_err_t MatterAwsOtaPublish(const char * const topic, const char * message, uint32_t message_len, uint8_t qos)
{
    if (topic == nullptr || (message == nullptr && message_len > 0))
    {
        return MATTER_AWS_ERR_INVAL;
    }

    // Caller-owned buffers must stay valid until the wait returns (completion via doneCb).
    MatterAwsMqttRequest req = {};
    req.op                   = MatterAwsMqttOp::Publish;
    req.qos                  = qos;
    req.ownsSlot             = false;
    req.topic                = topic;
    req.payload              = message;
    req.payloadLen           = message_len;

    const matterAws_err_t rc = MatterAwsPostMqttRequestAndWait(req);
    return (rc == MATTER_AWS_OK) ? MATTER_AWS_OK : MATTER_AWS_ERR_FAIL;
}

matterAws_err_t MatterAwsOtaUnsubscribe(const char * topic)
{
    if (topic == nullptr)
    {
        return MATTER_AWS_ERR_INVAL;
    }

    MatterAwsMqttRequest req = {};
    req.op                   = MatterAwsMqttOp::Unsubscribe;
    req.ownsSlot             = false;
    req.topic                = topic;

    const matterAws_err_t rc = MatterAwsPostMqttRequestAndWait(req);
    return (rc == MATTER_AWS_OK) ? MATTER_AWS_OK : MATTER_AWS_ERR_FAIL;
}

matterAws_err_t MatterAwsOtaSubscribe(const char * topic, uint8_t qos, callback_t subscribe_cb)
{
    if (topic == nullptr || subscribe_cb == nullptr)
    {
        return MATTER_AWS_ERR_INVAL;
    }

    MatterAwsMqttRequest req = {};
    req.op                   = MatterAwsMqttOp::Subscribe;
    req.qos                  = qos;
    req.ownsSlot             = false;
    req.topic                = topic;
    req.otaSubCb             = subscribe_cb;

    const matterAws_err_t rc = MatterAwsPostMqttRequestAndWait(req);
    return (rc == MATTER_AWS_OK) ? MATTER_AWS_OK : MATTER_AWS_ERR_FAIL;
}

matterAws_err_t MatterAwsOtaProcess()
{
    // Yield runs only on MatterAwsTaskFn — do not call MQTTYield from the OTA task.
    if (!init_complete)
    {
        return MATTER_AWS_ERR_FAIL;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsOtaClose()
{
    // Queue Stop — teardown runs on the AWS task.
    MatterAwsMqttRequest req = {};
    req.op                   = MatterAwsMqttOp::Stop;
    return MatterAwsPostMqttRequest(req);
}
#endif // SL_MATTER_ENABLE_AWS_OTA_FEAT

#else // !MATTER_AWS_USE_PAHO_NWP — legacy mqtt.c + MQTT_Transport_* path

#include "event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "MQTT_transport.h"
#include "mqtt.h"
#ifdef __cplusplus
}
#endif

static TaskHandle_t matterAwsTask         = nullptr;
static EventGroupHandle_t matterAwsEvents = nullptr;

mqtt_client_t * mqtt_client    = nullptr;
MQTT_Transport_t * transport   = nullptr;
matterAws_subscribe_cb gSubsCB = NULL;
static mqtt_transport_intf_t trans;
static matterAws_incoming_data_cb_t gIncomingDataCb = nullptr;

static bool init_complete;

static void MatterAwsMqttSubscribeCb(void * arg, mqtt_err_t err)
{
    (void) arg;
    ChipLogProgress(AppServer, "[MATTER_AWS] MQTT sub request callback: %d", (int) err);
}

static void LegacyIncomingPublishCb(void * arg, const char * topic, uint32_t tot_len)
{
    (void) arg;
    (void) topic;
    (void) tot_len;
}

static void LegacyIncomingDataCb(void * arg, const char * topic, uint16_t topic_len, const uint8_t * data, uint16_t len,
                                 uint8_t flags)
{
    if (gIncomingDataCb != nullptr)
    {
        gIncomingDataCb(arg, topic, topic_len, data, len, flags);
    }
}

matterAws_err_t MatterAwsMqttSubscribe(const char * topic, uint8_t qos, matterAws_incoming_data_cb_t data_cb)
{
    VerifyOrReturnError(topic != nullptr, MATTER_AWS_ERR_INVAL);
    gIncomingDataCb = data_cb;
    mqtt_set_inpub_callback(mqtt_client, LegacyIncomingPublishCb, LegacyIncomingDataCb, NULL);
    int mret = mqtt_subscribe(mqtt_client, topic, qos, MatterAwsMqttSubscribeCb, NULL);
    if (mret != ERR_OK)
    {
        ChipLogError(AppServer, "[MATTER_AWS] MQTT subscribe failed: %d", mret);
        return MATTER_AWS_ERR_FAIL;
    }
    return MATTER_AWS_OK;
}

static void MatterAwsMqttConnCb(mqtt_client_t * client, void * arg, mqtt_connection_status_t status)
{
    (void) client;
    (void) arg;

    ChipLogProgress(AppServer, "[MATTER_AWS] MQTT connection status: %u", status);
    if (status != MQTT_CONNECT_ACCEPTED)
    {
        VerifyOrReturn(matterAwsTask != nullptr && matterAwsEvents != nullptr,
                       ChipLogError(AppServer, "[MATTER_AWS] Task or events not initialized in MQTT callback"));
        xEventGroupSetBits(matterAwsEvents, SIGNAL_TRANSINTF_CONN_CLOSE);
        return;
    }
    if (gSubsCB != NULL)
        gSubsCB();
}

void MatterAwsTcpConnectCb(err_t err)
{
    ChipLogProgress(AppServer, "[MATTER_AWS] connection callback started");
    if (err == ERR_OK)
    {
        struct mqtt_connect_client_info_t connect_info;
        mqtt_err_t mret;
        memset(&connect_info, 0, sizeof(connect_info));

        char clientID[MATTER_AWS_CLIENTID_LENGTH] = { 0 };
        size_t length                             = 0;

        VerifyOrExit(MatterAwsGetClientId(clientID, MATTER_AWS_CLIENTID_LENGTH, &length) == CHIP_NO_ERROR,
                     ChipLogError(AppServer, "[MATTER_AWS] failed to fetch client ID"));

        connect_info.client_id = clientID;
#if MATTER_AWS_CLIENT_USER
        connect_info.client_user = MATTER_AWS_CLIENT_USER;
#endif
#if MATTER_AWS_CLIENT_PASS
        connect_info.client_pass = MATTER_AWS_CLIENT_PASS;
#endif
        connect_info.keep_alive = MATTER_AWS_KEEP_ALIVE;

        mret = mqtt_client_connect(mqtt_client, (void *) &trans, MatterAwsMqttConnCb, NULL, &connect_info);
        if (mret != ERR_OK)
        {
            ChipLogError(AppServer, "[MATTER_AWS] MQTT connection failed: %d", mret);
            init_complete = false;
            goto exit;
        }
        init_complete = true;
        return;
    }
    init_complete = false;
exit:
    VerifyOrReturn(matterAwsTask != nullptr && matterAwsEvents != nullptr,
                   ChipLogError(AppServer, "[MATTER_AWS] Task or events not initialized in TCP callback"));
    xEventGroupSetBits(matterAwsEvents, SIGNAL_TRANSINTF_CONN_CLOSE);
}

static void MatterAwsTaskFn(void * args)
{
    bool endLoop = false;
    err_t ret;
    gSubsCB                                     = reinterpret_cast<void (*)()>(args);
    mqtt_client                                 = mqtt_client_new();
    char ca_cert_buf[MATTER_AWS_CA_CERT_LENGTH] = { 0 };
    char cert_buf[MATTER_AWS_DEV_CERT_LENGTH]   = { 0 };
    char key_buf[MATTER_AWS_DEV_KEY_LENGTH]     = { 0 };
    char hostname[MATTER_AWS_HOSTNAME_LENGTH]   = { 0 };
    size_t ca_cert_length                       = 0;
    size_t cert_length                          = 0;
    size_t key_length                           = 0;
    size_t hostname_length                      = 0;

    VerifyOrExit(mqtt_client != NULL, ChipLogError(AppServer, "[MATTER_AWS] failed to create mqtt client"));

    memset(&trans, 0x00, sizeof(mqtt_transport_intf_t));
    transport = MQTT_Transport_Init(&trans, mqtt_client, matterAwsEvents);
    VerifyOrExit(transport != NULL, ChipLogError(AppServer, "[MATTER_AWS] failed to configure mqtt client"));

    VerifyOrExit(MatterAwsGetHostname(hostname, MATTER_AWS_HOSTNAME_LENGTH, &hostname_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch hostname"));
    VerifyOrExit(MatterAwsGetCACertificate(ca_cert_buf, MATTER_AWS_CA_CERT_LENGTH, &ca_cert_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch CA certificate"));
    VerifyOrExit(MatterAwsGetDeviceCertificate(cert_buf, MATTER_AWS_DEV_CERT_LENGTH, &cert_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch device certificate"));
    VerifyOrExit(MatterAwsGetDevicePrivKey(key_buf, MATTER_AWS_DEV_KEY_LENGTH, &key_length) == CHIP_NO_ERROR,
                 ChipLogError(AppServer, "[MATTER_AWS] failed to fetch device key"));

    if (ca_cert_length > 1 && cert_length > 1 && key_length > 1)
    {
        ret = MQTT_Transport_SSLConfigure(transport, (const u8_t *) ca_cert_buf, ca_cert_length, (const u8_t *) key_buf, key_length,
                                          NULL, 0, (const u8_t *) cert_buf, cert_length);
        VerifyOrExit(ERR_OK == ret, ChipLogError(AppServer, "[MATTER_AWS] failed to configure SSL to mqtt transport"));
    }

    ret = MQTT_Transport_Connect(transport, hostname, hostname_length, MATTER_AWS_SERVER_PORT, MatterAwsTcpConnectCb);
    VerifyOrExit(ERR_OK == ret, ChipLogError(AppServer, "[MATTER_AWS] transport connection failed: %d", ret));

    while (!endLoop)
    {
        EventBits_t event;
        event = xEventGroupWaitBits(matterAwsEvents,
                                    SIGNAL_TRANSINTF_RX | SIGNAL_TRANSINTF_TX_ACK | SIGNAL_TRANSINTF_CONN_CLOSE |
                                        SIGNAL_TRANSINTF_MBEDTLS_RX,
                                    1, 0, portMAX_DELAY);
        if (event & SIGNAL_TRANSINTF_CONN_CLOSE)
        {
            mqtt_close(mqtt_client, MQTT_CONNECT_DISCONNECTED);
            endLoop = true;
        }
        else
        {
            if (event & SIGNAL_TRANSINTF_RX)
            {
                mqtt_process(mqtt_client, SIGNAL_TRANSINTF_TX);
            }
            else if (event & SIGNAL_TRANSINTF_TX_ACK)
            {
                mqtt_process(mqtt_client, SIGNAL_TRANSINTF_TX_ACK);
            }
            if (event & SIGNAL_TRANSINTF_MBEDTLS_RX)
                transport_process_mbedtls_rx(transport);
        }
    }
    init_complete = false;

exit:
    if (matterAwsTask != nullptr)
    {
        vEventGroupDelete(matterAwsEvents);
        matterAwsEvents = nullptr;
        matterAwsTask   = nullptr;
    }
    vTaskDelete(NULL);
}

void MatterAwsPubRespCb(void * arg, mqtt_err_t err)
{
    (void) arg;
    ChipLogProgress(AppServer, "[MATTER_AWS] publish data %s", err != MQTT_ERR_OK ? "failed!" : "successful!");
}

matterAws_err_t MatterAwsInit(matterAws_subscribe_cb subs_cb)
{
    VerifyOrReturnError(matterAwsTask == nullptr, MATTER_AWS_OK);

    matterAwsEvents = xEventGroupCreate();
    if (!matterAwsEvents)
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to create event groups");
        return MATTER_AWS_ERR_FAIL;
    }

    if ((pdPASS !=
         xTaskCreate(MatterAwsTaskFn, MATTER_AWS_TASK_NAME, MATTER_AWS_TASK_STACK_SIZE, (void *) subs_cb, MATTER_AWS_TASK_PRIORITY,
                     &matterAwsTask)) ||
        !matterAwsTask)
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to create task");
        vEventGroupDelete(matterAwsEvents);
        return MATTER_AWS_ERR_MEM;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsMqttPublish(const char * topic, const char * payload)
{
    if (topic == nullptr || payload == nullptr)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid subject/content");
        return MATTER_AWS_ERR_INVAL;
    }
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_CONN;
    }
    matterAws_buff_t buffValue;
    buffValue.dataP   = (uint8_t *) payload;
    buffValue.dataLen = strlen(payload);
    if (MQTT_ERR_OK !=
        mqtt_publish(mqtt_client, topic, buffValue.dataP, buffValue.dataLen, MQTT_QOS_0, 0, MatterAwsPubRespCb, NULL))
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to publish");
        return MATTER_AWS_ERR_PUBLISH;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsSendMsg(const char * subject, const char * content)
{
    return MatterAwsMqttPublish(subject, content);
}

#ifdef SL_MATTER_ENABLE_AWS_OTA_FEAT

struct sub_cb_info sub_info;

int MatterAwsInitStatus()
{
    return init_complete ? 1 : 0;
}

static void MatterAwsOtaMqttIncomingDataCb(void * arg, const char * topic, u16_t topic_len, const u8_t * data, u16_t len,
                                           u8_t flags)
{
    (void) arg;
    u8_t buff[1500] = { 0 };
    memcpy(buff, data, LWIP_MIN(len, sizeof(buff)));
    ChipLogProgress(AppServer, "[MATTER_AWS] incoming_data_callback: len(%u), flags(%u), topic_len(%d)", len, flags, topic_len);
    sub_info.cb(topic, topic_len, (char *) buff, len);
}
static void MatterAwsOtaMqttIncomingPublishCb(void * arg, const char * topic, u32_t tot_len)
{
    (void) arg;
    ChipLogProgress(AppServer, "[MATTER_AWS] incoming_publish_cb: topic (%s), len (%d)", topic, (int) tot_len);
}

matterAws_err_t MatterAwsOtaPublish(const char * const topic, const char * message, uint32_t message_len, uint8_t qos)
{
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_FAIL;
    }
    if (MQTT_ERR_OK != mqtt_publish(mqtt_client, topic, message, message_len, qos, 0, MatterAwsPubRespCb, NULL))
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to publish");
        return MATTER_AWS_ERR_FAIL;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsOtaUnsubscribe(const char * topic)
{
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_FAIL;
    }
    if (MQTT_ERR_OK != mqtt_unsubscribe(mqtt_client, topic, MatterAwsMqttSubscribeCb, NULL))
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to unsubscribe");
        return MATTER_AWS_ERR_FAIL;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsOtaSubscribe(const char * topic, uint8_t qos, callback_t subscribe_cb)
{
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_FAIL;
    }
    sub_info.sub_topic = (char *) topic;
    sub_info.cb        = subscribe_cb;
    gIncomingDataCb    = MatterAwsOtaMqttIncomingDataCb;
    mqtt_set_inpub_callback(mqtt_client, MatterAwsOtaMqttIncomingPublishCb, MatterAwsOtaMqttIncomingDataCb, NULL);
    if (mqtt_subscribe(mqtt_client, topic, qos, MatterAwsMqttSubscribeCb, NULL) != ERR_OK)
    {
        ChipLogError(AppServer, "[MATTER_AWS] failed to subscribe");
        return MATTER_AWS_ERR_FAIL;
    }
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsOtaProcess()
{
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_FAIL;
    }
    mqtt_process(mqtt_client, 0);
    return MATTER_AWS_OK;
}

matterAws_err_t MatterAwsOtaClose()
{
    if (!init_complete)
    {
        ChipLogError(AppServer, "[MATTER_AWS] invalid state");
        return MATTER_AWS_ERR_FAIL;
    }
    mqtt_close(mqtt_client, MQTT_CONNECT_DISCONNECTED);
    return MATTER_AWS_OK;
}
#endif // SL_MATTER_ENABLE_AWS_OTA_FEAT

#endif // MATTER_AWS_USE_PAHO_NWP
