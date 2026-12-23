#include "SMA_CAN.h"

namespace
{
    constexpr uint32_t kTwaiQueueLen = 10; // both TWAI queues
    // Frames drained per readMessages() call, so a flooded bus can't
    // starve canTask's status TX; the rest wait in the queue.
    constexpr int kRxBatchMax = 10;
}

SMA_CAN::SMA_CAN() : _debugCb(nullptr), _ticker35E(0),
                     _driverDown(false), _startFailed(false), _recoveryTimer(0) {}

void SMA_CAN::setDebugCallback(LogSink cb)
{
    _debugCb = cb;
}

bool SMA_CAN::begin(gpio_num_t txPin, gpio_num_t rxPin, gpio_num_t sePin)
{
    _txPin = txPin;
    _rxPin = rxPin;
    _sePin = sePin;

    if (_sePin != GPIO_NUM_NC)
    {
        pinMode(_sePin, OUTPUT);
        digitalWrite(_sePin, LOW); // LOW = High Speed TX Mode. HIGH = Sleep Mode.
    }

    // A failed boot start is retried by checkBusHealth() like a bus-off
    // recovery - the SMA must not be left without frames until reboot.
    bool ok = startDriver();
    if (!ok)
        markDriverDown();
    return ok;
}

bool SMA_CAN::startDriver()
{
    twai_general_config_t g_config = TWAI_GENERAL_CONFIG_DEFAULT(_txPin, _rxPin, TWAI_MODE_NORMAL);
    g_config.tx_queue_len = kTwaiQueueLen;
    g_config.rx_queue_len = kTwaiQueueLen;
    g_config.alerts_enabled = TWAI_ALERT_TX_SUCCESS; // for takeTxAck()

    twai_timing_config_t t_config = TWAI_TIMING_CONFIG_500KBITS();
    twai_filter_config_t f_config = TWAI_FILTER_CONFIG_ACCEPT_ALL();

    bool ok = false;
    if (twai_driver_install(&g_config, &t_config, &f_config) == ESP_OK)
    {
        if (twai_start() == ESP_OK)
            ok = true;
        else
            // Installed but not started: uninstall, or every later install
            // fails with ESP_ERR_INVALID_STATE and recovery never succeeds.
            twai_driver_uninstall();
    }

    // Edge-triggered: one failure line per retry streak is enough.
    if (ok)
        logTo(_debugCb, "[CAN] TWAI Driver installed and running at 500kbps.\n");
    else if (!_startFailed)
        logTo(_debugCb, "[CAN] Failed to initialize TWAI Driver - retrying every second.\n");
    _startFailed = !ok;
    return ok;
}

void SMA_CAN::markDriverDown()
{
    _driverDown = true;
    _recoveryTimer = millis();
}

void SMA_CAN::checkBusHealth()
{
    if (_driverDown)
    {
        // Strict >, and unsigned subtraction keeps this correct across a
        // millis() wraparound (~49 days uptime).
        if (millis() - _recoveryTimer > SMAFrames::kBusRecoveryBackoffMs)
        {
            if (!_startFailed)
                logTo(_debugCb, "[CAN] Reinstalling TWAI Driver...\n");
            if (startDriver())
                _driverDown = false;
            else
                _recoveryTimer = millis();
        }
        return;
    }

    twai_status_info_t twai_stat;
    if (twai_get_status_info(&twai_stat) != ESP_OK)
        return;

    if (twai_stat.state == TWAI_STATE_BUS_OFF)
    {
        markDriverDown();
        logTo(_debugCb, "[CAN] Bus-Off! Bypassing ESP-IDF bug with a nuclear driver reset...\n");
        twai_driver_uninstall();
    }
}

bool SMA_CAN::takeTxAck()
{
    uint32_t alerts = 0;
    return !_driverDown && twai_read_alerts(&alerts, 0) == ESP_OK && (alerts & TWAI_ALERT_TX_SUCCESS);
}

void SMA_CAN::sendFrame(uint32_t id, uint8_t dlc, const uint8_t *data)
{
    twai_status_info_t twai_stat;
    if (twai_get_status_info(&twai_stat) != ESP_OK || twai_stat.state != TWAI_STATE_RUNNING)
    {
        return;
    }

    twai_message_t msg = {}; // zero flags/padding; msg.data had uninitialized tail bytes
    msg.identifier = id;
    msg.data_length_code = dlc;
    for (int i = 0; i < dlc; i++)
    {
        msg.data[i] = data[i];
    }

    twai_transmit(&msg, 0);
}

void SMA_CAN::sendStatus(const SMAFrames::SMATxData &data)
{
    if (_driverDown)
        return;

    uint8_t nextTicker;
    SMAFrames::TxFrameSet frameSet = SMAFrames::encodeStatus(data, _ticker35E, nextTicker);
    _ticker35E = nextTicker;

    for (int i = 0; i < frameSet.count; i++)
    {
        const SMAFrames::CanFrame &f = frameSet.frames[i];
        sendFrame(f.id, f.dlc, f.data);
    }
}

void SMA_CAN::readMessages(DashboardData &dashboardOut)
{
    if (_driverDown)
        return;

    twai_message_t in_msg;
    int msgCount = 0;

    // Count first, so the 11th frame isn't dequeued and then dropped
    // unread once the batch limit is hit.
    while (msgCount < kRxBatchMax && twai_receive(&in_msg, 0) == ESP_OK)
    {
        msgCount++;

        SMAFrames::RxUpdate update;
        if (SMAFrames::decodeFrame(in_msg.identifier, in_msg.data, in_msg.data_length_code, update))
        {
            if (update.hasChargeMode)
                dashboardOut.smaChargeMode = update.chargeMode;
            if (update.hasGridPresent)
                dashboardOut.gridPresent = update.gridPresent;
        }
    }
}