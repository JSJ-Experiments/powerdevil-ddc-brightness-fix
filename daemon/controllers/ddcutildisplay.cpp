/*  This file is part of the KDE project
 *    SPDX-FileCopyrightText: 2023 Quang Ngô <ngoquang2708@gmail.com>
 *
 *    SPDX-License-Identifier: LGPL-2.0-only
 *
 */

#include "ddcutildisplay.h"

#include <powerdevil_debug.h>

#include <QCryptographicHash>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <span>

using namespace std::chrono_literals;

// https://github.com/digitaltrails/vdu_controls/blob/master/README.md#does-adjusting-a-vdu-affect-its-lifespan-or-health
// coalesce rapid slider movements into a single write, feels immediate on slider clicks/longer drags
constexpr std::chrono::milliseconds s_initialWriteDelay = 50ms;
// vdu_controls recommend half second delay
constexpr std::chrono::milliseconds s_debounceInterval = 500ms;
constexpr std::array<std::chrono::milliseconds, 3> s_backoffRetryIntervals = {1s, 2s, 3s};

// For monitors or compositors with an incorrect DDC brightness scale, these
// optional environment variables make it possible to experiment without a
// rebuild. Per-display variables are preferred: append `_EDID_<SHA256>` to a
// variable name, where the SHA-256 identifies the display's first EDID block.
// A global variable remains a backwards-compatible fallback.
constexpr auto s_inputMaxEnv = "POWERDEVIL_DDC_BRIGHTNESS_INPUT_MAX";
constexpr auto s_outputMaxEnv = "POWERDEVIL_DDC_BRIGHTNESS_OUTPUT_MAX";
constexpr auto s_wrapMinEnv = "POWERDEVIL_DDC_BRIGHTNESS_WRAP_MIN";
constexpr auto s_wrapMaxEnv = "POWERDEVIL_DDC_BRIGHTNESS_WRAP_MAX";
constexpr auto s_wrapGammaEnv = "POWERDEVIL_DDC_BRIGHTNESS_WRAP_GAMMA";
constexpr auto s_setDelayEnv = "POWERDEVIL_DDC_BRIGHTNESS_DELAY_MS";

QByteArray perDisplayEnvironmentSuffix(const QByteArray &edid)
{
    if (edid.isEmpty()) {
        return {};
    }
    return "EDID_" + QCryptographicHash::hash(edid, QCryptographicHash::Sha256).toHex().toUpper();
}

QByteArray perDisplayEnvironmentName(const char *baseName, const QByteArray &edid)
{
    const QByteArray suffix = perDisplayEnvironmentSuffix(edid);
    return suffix.isEmpty() ? QByteArray() : QByteArray(baseName) + '_' + suffix;
}

int positiveEnvironmentValue(const char *globalName, const QByteArray &edid)
{
    bool ok = false;
    const QByteArray perDisplayName = perDisplayEnvironmentName(globalName, edid);
    if (!perDisplayName.isEmpty()) {
        const int perDisplayValue = qEnvironmentVariableIntValue(perDisplayName.constData(), &ok);
        if (ok && perDisplayValue > 0) {
            return perDisplayValue;
        }
    }

    const int globalValue = qEnvironmentVariableIntValue(globalName, &ok);
    return ok && globalValue > 0 ? globalValue : 0;
}

int nonNegativeEnvironmentValue(const char *globalName, const QByteArray &edid)
{
    auto valueForName = [](const char *name) {
        bool ok = false;
        const int value = qEnvironmentVariableIntValue(name, &ok);
        return ok && value >= 0 ? value : -1;
    };

    const QByteArray perDisplayName = perDisplayEnvironmentName(globalName, edid);
    if (!perDisplayName.isEmpty()) {
        if (const int perDisplayValue = valueForName(perDisplayName.constData()); perDisplayValue >= 0) {
            return perDisplayValue;
        }
    }
    return valueForName(globalName);
}

double positiveEnvironmentDouble(const char *globalName, const QByteArray &edid)
{
    auto valueForName = [](const char *name) {
        bool ok = false;
        const double value = qgetenv(name).toDouble(&ok);
        return ok && value > 0.0 ? value : 0.0;
    };

    const QByteArray perDisplayName = perDisplayEnvironmentName(globalName, edid);
    if (!perDisplayName.isEmpty()) {
        if (const double perDisplayValue = valueForName(perDisplayName.constData()); perDisplayValue > 0.0) {
            return perDisplayValue;
        }
    }
    return valueForName(globalName);
}

struct BrightnessRangeConfig {
    int targetMax = 0;
    int inputMax = 0;
    int wrapMin = 0;
    int wrapMax = 0;
    double wrapGamma = 1.0;
    bool useWrap = false;
};

BrightnessRangeConfig brightnessRangeConfig(int monitorMaxBrightness, const QByteArray &edid)
{
    const int outputMax = std::min(monitorMaxBrightness, positiveEnvironmentValue(s_outputMaxEnv, edid));
    const int targetMax = outputMax > 0 ? outputMax : monitorMaxBrightness;
    const int inputMax = positiveEnvironmentValue(s_inputMaxEnv, edid);
    const int wrapMin = positiveEnvironmentValue(s_wrapMinEnv, edid);
    const int wrapMax = positiveEnvironmentValue(s_wrapMaxEnv, edid);
    const double configuredGamma = positiveEnvironmentDouble(s_wrapGammaEnv, edid);
    const double wrapGamma = configuredGamma > 0.0 ? configuredGamma : 1.0;
    // Some non-conforming monitors have a second, dimmer brightness segment
    // immediately after their configured normal maximum. Keep the whole
    // sequence within the VCP maximum, but make the segment join explicit:
    // wrapMin..wrapMax, then 0..targetMax. This is per-display and opt-in.
    const bool useWrap = inputMax > 0 && wrapMin > targetMax && wrapMax >= wrapMin && wrapMax <= monitorMaxBrightness;
    return {
        .targetMax = targetMax,
        .inputMax = inputMax,
        .wrapMin = wrapMin,
        .wrapMax = wrapMax,
        .wrapGamma = wrapGamma,
        .useWrap = useWrap,
    };
}

int effectiveMaxBrightness(int monitorMaxBrightness, const QByteArray &edid)
{
    const BrightnessRangeConfig cfg = brightnessRangeConfig(monitorMaxBrightness, edid);
    return cfg.inputMax > 0 ? cfg.inputMax : cfg.targetMax;
}

int mappedBrightness(int value, int monitorMaxBrightness, const QByteArray &edid)
{
    const BrightnessRangeConfig cfg = brightnessRangeConfig(monitorMaxBrightness, edid);

    if (cfg.useWrap) {
        const int wrapCount = cfg.wrapMax - cfg.wrapMin + 1;
        const int fullCount = wrapCount + cfg.targetMax + 1;
        const double normalizedValue = std::clamp(value, 0, cfg.inputMax) / static_cast<double>(cfg.inputMax);
        const int sequenceIndex = std::clamp(qRound(std::pow(normalizedValue, cfg.wrapGamma) * (fullCount - 1)), 0, fullCount - 1);
        return sequenceIndex < wrapCount ? cfg.wrapMin + sequenceIndex : sequenceIndex - wrapCount;
    }

    if (cfg.inputMax > 0) {
        return std::clamp(qRound(std::clamp(value, 0, cfg.inputMax) * (cfg.targetMax / static_cast<double>(cfg.inputMax))), 0, cfg.targetMax);
    }
    return std::clamp(value, 0, cfg.targetMax);
}

int unmappedBrightness(int rawValue, int monitorMaxBrightness, const QByteArray &edid)
{
    const BrightnessRangeConfig cfg = brightnessRangeConfig(monitorMaxBrightness, edid);
    const int clampedRaw = std::clamp(rawValue, 0, monitorMaxBrightness);

    if (cfg.useWrap) {
        const int wrapCount = cfg.wrapMax - cfg.wrapMin + 1;
        const int fullCount = wrapCount + cfg.targetMax + 1;
        int sequenceIndex = fullCount - 1;
        if (clampedRaw >= cfg.wrapMin && clampedRaw <= cfg.wrapMax) {
            sequenceIndex = clampedRaw - cfg.wrapMin;
        } else if (clampedRaw <= cfg.targetMax) {
            sequenceIndex = wrapCount + clampedRaw;
        }
        const double ratio = fullCount > 1 ? sequenceIndex / static_cast<double>(fullCount - 1) : 1.0;
        const double normalizedValue = std::pow(ratio, 1.0 / cfg.wrapGamma);
        return std::clamp(qRound(normalizedValue * cfg.inputMax), 0, cfg.inputMax);
    }

    if (cfg.inputMax > 0) {
        if (cfg.targetMax <= 0) {
            return 0;
        }
        return std::clamp(qRound(std::clamp(clampedRaw, 0, cfg.targetMax) * (cfg.inputMax / static_cast<double>(cfg.targetMax))), 0, cfg.inputMax);
    }
    return std::clamp(clampedRaw, 0, cfg.targetMax);
}

#ifdef WITH_DDCUTIL
constexpr DDCA_Vcp_Feature_Code BRIGHTNESS_VCP_FEATURE_CODE = 0x10;

DDCutilDisplay::DDCutilDisplay(DDCA_Display_Ref displayRef, QMutex *openDisplayMutex)
    : m_displayRef(displayRef)
    , m_brightnessWorker(new BrightnessWorker)
    , m_timer(new QTimer(this))
    , m_retryCounter(0)
    , m_openDisplayMutex(openDisplayMutex)
    , m_brightness(-1)
    , m_maxBrightness(-1)
    , m_supportsBrightness(false)
    , m_deferredWhileAsleep(false)
{
    Q_ASSERT(m_displayRef != nullptr);

    qCDebug(POWERDEVIL) << "[DDCutilDisplay]: Creating display info and handle from display reference...";
    DDCA_Status status = DDCRC_OK;

    //
    // Part 1: display info

    DDCA_Display_Info *displayInfo = nullptr;
    if (status = ddca_get_display_info(m_displayRef, &displayInfo); status != DDCRC_OK || !displayInfo) {
        qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_get_display_info" << status;
        m_brightnessWorker->deleteLater();
        m_brightnessWorker = nullptr;
        return;
    }
    m_label = QString::fromLocal8Bit(displayInfo->model_name);
    m_ioPath = displayInfo->path;
    m_id = DDCutilDisplay::generatePathId(displayInfo->path);
    // the EDID is always guaranteed to be at least 128 bytes long
    static_assert(sizeof(DDCA_Display_Info::edid_bytes) == 128);
    std::ranges::copy(std::span(displayInfo->edid_bytes, 128), std::back_inserter(m_edidData));

    ddca_free_display_info(displayInfo);

    const QByteArray rangeSuffix = perDisplayEnvironmentSuffix(m_edidData);
    if (!rangeSuffix.isEmpty()) {
        qCInfo(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "per-display DDC brightness range suffix:" << rangeSuffix;
    }

    // Part 2 in init(), which can be retried if supportsBrightness() is still false
    init();

    //
    // Part 3: timer & worker setup

    m_timer->setSingleShot(true);
    connect(m_timer, &QTimer::timeout, this, [this]() {
        if (!m_supportsBrightness) {
            init();
            if (m_supportsBrightness) {
                m_retryCounter = 0;
                Q_EMIT supportsBrightnessChanged(true);
                Q_EMIT retryInitFinished(true);
            } else {
                if (m_retryCounter < s_backoffRetryIntervals.size()) {
                    m_timer->start(s_backoffRetryIntervals[m_retryCounter]);
                    ++m_retryCounter;
                    qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "init retry in" << m_timer->interval() << "ms, attempt" << m_retryCounter;
                } else {
                    m_retryCounter = 0;
                    qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "failed to initialize DDC/CI brightness";
                    Q_EMIT retryInitFinished(false);
                }
            }
        } else {
            onSetBrightnessTimeout();
        }
    });

    m_brightnessWorker->moveToThread(&m_brightnessWorkerThread);
    connect(&m_brightnessWorkerThread, &QThread::finished, m_brightnessWorker, &QObject::deleteLater);
    connect(this, &DDCutilDisplay::ddcBrightnessChangeRequested, m_brightnessWorker, &BrightnessWorker::ddcSetBrightness);
    connect(m_brightnessWorker, &BrightnessWorker::ddcBrightnessChangeApplied, this, &DDCutilDisplay::ddcBrightnessChangeFinished);
    m_brightnessWorkerThread.start();
}

void DDCutilDisplay::init()
{
    // Part 2: temporarily opened display handle
    //
    // We don't want to keep it open permanently, because doing so will block other programs
    // backed by libddcutil (like the ddcutil CLI itself) from functioning.

    {
        // We can't conflict with this object's own brightness setter, but we could conflict with
        // the brightness setter of a different, previously created object running simultaneously.
        QMutexLocker locker(m_openDisplayMutex);

        DDCA_Status status = DDCRC_OK;
        DDCA_Display_Handle displayHandle = nullptr;
        if (status = ddca_open_display2(m_displayRef, true, &displayHandle); status != DDCRC_OK) {
            qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_open_display2" << status;
            return;
        }

        DDCA_Non_Table_Vcp_Value value;
        if (status = ddca_get_non_table_vcp_value(displayHandle, BRIGHTNESS_VCP_FEATURE_CODE, &value); status != DDCRC_OK) {
            qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_get_non_table_vcp_value" << status;
        } else {
            const int rawBrightness = value.sh << 8 | value.sl;
            const int hardwareMaxBrightness = value.mh << 8 | value.ml;
            if (hardwareMaxBrightness <= 0) {
                qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "reported invalid VCP max brightness:" << hardwareMaxBrightness;
            } else {
                // Report brightness and max in the same input scale that setBrightness() accepts.
                m_maxBrightness = effectiveMaxBrightness(hardwareMaxBrightness, m_edidData);
                m_brightness = unmappedBrightness(rawBrightness, hardwareMaxBrightness, m_edidData);
                m_supportsBrightness = true;
            }
        }

        if (status = ddca_close_display(displayHandle); status != DDCRC_OK) {
            qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_close_display" << status;
        }
    }
}

DDCA_IO_Path DDCutilDisplay::ioPath() const
{
    return m_ioPath;
}

QString DDCutilDisplay::generatePathId(const DDCA_IO_Path &displayPath)
{
    switch (displayPath.io_mode) {
    case DDCA_IO_I2C:
        return QStringLiteral("i2c:%1").arg(displayPath.path.i2c_busno);
    case DDCA_IO_USB:
        return QStringLiteral("usb:%1").arg(displayPath.path.hiddev_devno);
    }
    return QString();
}
#endif

DDCutilDisplay::~DDCutilDisplay()
{
#ifdef WITH_DDCUTIL
    if (m_brightnessWorkerThread.isRunning()) {
        m_brightnessWorkerThread.quit();
        m_brightnessWorkerThread.wait();
    } else if (m_brightnessWorker) {
        m_brightnessWorker->deleteLater();
        m_brightnessWorker = nullptr;
    }
#endif
}

QString DDCutilDisplay::id() const
{
    return m_id;
}

QString DDCutilDisplay::label() const
{
    return m_label;
}

int DDCutilDisplay::knownSafeMinBrightness() const
{
    // External monitors are not known to turn off completely when their brightness goes to 0.
    return 0;
}

int DDCutilDisplay::maxBrightness() const
{
    return m_maxBrightness;
}

int DDCutilDisplay::brightness() const
{
    return m_brightness;
}

void DDCutilDisplay::scheduleRetryInit()
{
#ifdef WITH_DDCUTIL
    if (m_supportsBrightness || m_timer->isActive()) {
        return;
    }
    m_timer->start(s_backoffRetryIntervals[m_retryCounter]);
    ++m_retryCounter;
    qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "scheduling first init retry in" << m_timer->interval() << "ms";
#endif
}

void DDCutilDisplay::retryDeferredWrite()
{
#ifdef WITH_DDCUTIL
    if (!m_supportsBrightness || !m_deferredWhileAsleep) {
        return;
    }
    m_deferredWhileAsleep = false;
    m_pendingBrightness.reset();
    m_retryCounter = 0;
    const int configuredDelay = nonNegativeEnvironmentValue(s_setDelayEnv, m_edidData);
    m_timer->start(configuredDelay >= 0 ? std::chrono::milliseconds(configuredDelay) : s_initialWriteDelay);
#endif
}

void DDCutilDisplay::setBrightness(int value)
{
#ifdef WITH_DDCUTIL
    if (m_supportsBrightness) {
        // Do not send values outside the range advertised by the monitor. In
        // particular, negative values would otherwise be encoded as 0xffff
        // and values above the monitor maximum can trigger undefined OSD
        // behaviour on non-conforming DDC/CI implementations.
        // Keep the original request until the worker reads the monitor's
        // current maximum and maps it exactly once immediately before writing.
        // Mapping here as well would apply a configured scale twice.
        m_brightness = m_maxBrightness > 0 ? std::clamp(value, 0, m_maxBrightness) : std::max(value, 0);
        m_deferredWhileAsleep = false;
        m_pendingBrightness.reset();
        m_retryCounter = 0;
        // Use Plasma's default coalescing delay unless overridden for this display.
        const int configuredDelay = nonNegativeEnvironmentValue(s_setDelayEnv, m_edidData);
        m_timer->start(configuredDelay >= 0 ? std::chrono::milliseconds(configuredDelay) : s_initialWriteDelay);
    }
#endif
}

void DDCutilDisplay::onSetBrightnessTimeout()
{
    if (m_pendingBrightness != m_brightness) {
        m_pendingBrightness = m_brightness;
        m_retryCounter = 0;
    } else if (m_retryCounter == 0) {
        m_pendingBrightness.reset();
        return;
    }
    Q_EMIT ddcBrightnessChangeRequested(m_pendingBrightness.value(), this);
}

void DDCutilDisplay::ddcBrightnessChangeFinished(bool success, bool isAsleep)
{
    if (!success) {
        if (m_retryCounter < s_backoffRetryIntervals.size()) {
            m_timer->start(s_backoffRetryIntervals[m_retryCounter]);
            ++m_retryCounter;
            qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "retrying to set DDC/CI brightness in" << m_timer->interval()
                                  << "milliseconds - attempt no." << m_retryCounter;
            return;
        }
        if (isAsleep) {
            qCDebug(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "is in DPMS sleep; keeping display and deferring DDC/CI write";
            m_pendingBrightness.reset();
            m_retryCounter = 0;
            m_deferredWhileAsleep = true;
            return;
        }
        qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "failed to set DDC/CI brightness";
        m_pendingBrightness.reset();
        m_supportsBrightness = false;
        Q_EMIT supportsBrightnessChanged(false);
        return;
    }

    if (m_retryCounter > 0) { // only yell if we also logged the "retrying" message
        qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << m_label << "succeeded to set DDC/CI brightness";
    }
    m_deferredWhileAsleep = false;
    m_retryCounter = 0;
    m_timer->start(s_debounceInterval);
}

void BrightnessWorker::ddcSetBrightness(int value, DDCutilDisplay *display)
{
#ifdef WITH_DDCUTIL
    qCDebug(POWERDEVIL) << "[DDCutilDisplay]:" << display->m_label << "setting brightness to" << value << "with temporary display handle";

    DDCA_Display_Handle displayHandle = nullptr;
    DDCA_Status status = DDCRC_OK;

    {
        QMutexLocker locker(display->m_openDisplayMutex);

        if (status = ddca_open_display2(display->m_displayRef, true, &displayHandle); status != DDCRC_OK) {
            qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_open_display2" << status;
        } else {
            DDCA_Non_Table_Vcp_Value vcpValue;
            if (status = ddca_get_non_table_vcp_value(displayHandle, BRIGHTNESS_VCP_FEATURE_CODE, &vcpValue); status != DDCRC_OK) {
                qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_get_non_table_vcp_value" << status;
            } else {
                const int currentBrightness = vcpValue.sh << 8 | vcpValue.sl;
                const int hardwareMaxBrightness = vcpValue.mh << 8 | vcpValue.ml;
                if (hardwareMaxBrightness <= 0) {
                    qCWarning(POWERDEVIL) << "[DDCutilDisplay]:" << display->m_label << "reported invalid VCP max brightness:" << hardwareMaxBrightness;
                    status = DDCRC_BAD_DATA;
                } else {
                    // Only write after verifying the current VCP range.
                    const int boundedValue = mappedBrightness(value, hardwareMaxBrightness, display->m_edidData);
                    if (value != boundedValue) {
                        qCWarning(POWERDEVIL) << "DDC/CI brightness request for" << display->m_label << value << "mapped to" << boundedValue << "/"
                                              << hardwareMaxBrightness;
                    }

                    if (boundedValue == currentBrightness) {
                        qCDebug(POWERDEVIL) << "[DDCutilDisplay]:" << display->m_label << "hardware brightness already at" << boundedValue;
                    } else {
                        const uint8_t sh = boundedValue >> 8 & 0xff;
                        const uint8_t sl = boundedValue & 0xff;
                        if (status = ddca_set_non_table_vcp_value(displayHandle, BRIGHTNESS_VCP_FEATURE_CODE, sh, sl); status != DDCRC_OK) {
                            qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_set_non_table_vcp_value" << status;
                        }
                    }
                }
            }

            if (DDCA_Status closeStatus = ddca_close_display(displayHandle); closeStatus != DDCRC_OK) {
                qCWarning(POWERDEVIL) << "[DDCutilDisplay]: ddca_close_display" << closeStatus;
                if (status == DDCRC_OK) {
                    status = closeStatus;
                }
            }
        }
    }

#ifdef DDCRC_DPMS_ASLEEP
    const bool isAsleep = (status == DDCRC_DPMS_ASLEEP);
#else
    const bool isAsleep = false;
#endif
    Q_EMIT ddcBrightnessChangeApplied(status == DDCRC_OK, isAsleep);
#endif
}

bool DDCutilDisplay::supportsBrightness() const
{
    return m_supportsBrightness;
}

std::optional<QByteArray> DDCutilDisplay::edidData() const
{
#ifdef WITH_DDCUTIL
    return m_edidData;
#else
    return std::nullopt;
#endif
}

bool DDCutilDisplay::usesDdcCi() const
{
    return true;
}

#include "moc_ddcutildisplay.cpp"
