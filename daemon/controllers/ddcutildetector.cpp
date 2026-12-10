/*  This file is part of the KDE project
 *    SPDX-FileCopyrightText: 2017 Dorian Vogel <dorianvogel@gmail.com>
 *    SPDX-FileCopyrightText: 2024 Jakob Petsovits <jpetso@petsovits.com>
 *
 *    SPDX-License-Identifier: LGPL-2.0-only
 *
 */

#include "ddcutildetector.h"

#include <powerdevil_debug.h>

#include <KIdleTime>
#include <KScreen/ConfigMonitor>
#include <QMutex>
#include <QScopeGuard>
#include <QTimer>

#include <chrono>
#include <cstdlib>
#include <map>
#include <memory> // std::unique_ptr
#include <span>

using namespace std::chrono_literals;

constexpr std::chrono::milliseconds s_initialFallbackRedetectDelay = 2s;
constexpr std::chrono::milliseconds s_maxFallbackRedetectDelay = 30s;
constexpr std::chrono::milliseconds s_wakeRedetectDelay = 1s;

#ifdef WITH_DDCUTIL
#include <ddcutil_c_api.h>

#include "ddcutildisplay.h"

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
void ddcaCallback(DDCA_Display_Status_Event event);
#endif

class DDCutilPrivateSingleton : public QObject
{
    Q_OBJECT

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    friend void ddcaCallback(DDCA_Display_Status_Event event);
#endif
    friend class DDCutilDetector;

public:
    static DDCutilPrivateSingleton &instance();

private:
    explicit DDCutilPrivateSingleton();
    ~DDCutilPrivateSingleton();

    void detect();
    const std::map<QString, std::unique_ptr<DDCutilDisplay>> &displays();

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    void displayStatusChanged(DDCA_Display_Status_Event &event);
#endif

Q_SIGNALS:
    void displaysChanged();

    // emitted from the ddcutil callback from potentially outside the object's thread
    void displayAdded();
    void displayRemoved(const QString &id);
    void displaySlept(const QString &id);

private Q_SLOTS:
    void redetect();
    void removeDisplay(const QString &id, bool scheduleRecovery = false);
    void onWakeupOrConfigChanged();

private:
    void scheduleFallbackRedetect();

    std::map<QString, std::unique_ptr<DDCutilDisplay>> m_displays;
    std::map<QString, std::unique_ptr<DDCutilDisplay>> m_pendingDisplays;
    // ddcutil has global state, let's avoid simultaneous access to its open display map
    QMutex m_openDisplayMutex;
    QTimer m_fallbackRedetectTimer;
    std::chrono::milliseconds m_fallbackRedetectDelay = s_initialFallbackRedetectDelay;
    bool m_performedDetection = false;
    bool m_noDdcutil = false;
    bool m_callbackRegistered = false;
    bool m_displayWatchActive = false;
    bool m_sawUnreadyDisplay = false;
    bool m_needsFallbackRedetect = false;
};

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
void ddcaCallback(DDCA_Display_Status_Event event)
{
    DDCutilPrivateSingleton::instance().displayStatusChanged(event);
}
#endif

DDCutilPrivateSingleton &DDCutilPrivateSingleton::instance()
{
    static DDCutilPrivateSingleton singleton;
    return singleton;
}

DDCutilPrivateSingleton::DDCutilPrivateSingleton()
{
    m_fallbackRedetectTimer.setSingleShot(true);
    connect(&m_fallbackRedetectTimer, &QTimer::timeout, this, &DDCutilPrivateSingleton::redetect);

    m_noDdcutil = qEnvironmentVariableIntValue("POWERDEVIL_NO_DDCUTIL") > 0;
    if (m_noDdcutil) {
        return;
    }

    connect(KIdleTime::instance(), &KIdleTime::resumingFromIdle, this, &DDCutilPrivateSingleton::onWakeupOrConfigChanged);
    connect(KScreen::ConfigMonitor::instance(), &KScreen::ConfigMonitor::configurationChanged, this, &DDCutilPrivateSingleton::onWakeupOrConfigChanged);

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 0, 0)
    qCDebug(POWERDEVIL) << "[DDCutilDetector]: Initializing ddcutil API (create ddcutil configuration file for tracing & more)...";
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    DDCA_Status status = ddca_init2(nullptr, DDCA_SYSLOG_NOTICE, DDCA_INIT_OPTIONS_CLIENT_OPENED_SYSLOG, nullptr);
#else
    DDCA_Status status = ddca_init(nullptr, DDCA_SYSLOG_NOTICE, DDCA_INIT_OPTIONS_CLIENT_OPENED_SYSLOG);
#endif

    if (status < 0) {
        m_noDdcutil = true;
        qCWarning(POWERDEVIL) << "[DDCutilDetector]: Could not initialize ddcutil API. Not using DDC for monitor brightness.";
        return;
    }
#endif
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    const DDCA_Status callbackStatus = ddca_register_display_status_callback(ddcaCallback);
    if (callbackStatus != DDCRC_OK) {
        qCWarning(POWERDEVIL) << "[DDCutilDetector]: Failed to initialize display-status callback:" << callbackStatus << ddca_rc_desc(callbackStatus)
                              << "- falling back to redetection after a display disappears";
        return;
    }
    m_callbackRegistered = true;

    connect(this, &DDCutilPrivateSingleton::displayAdded, this, &DDCutilPrivateSingleton::redetect);
    connect(this, &DDCutilPrivateSingleton::displayRemoved, this, [this](const QString &id) {
        removeDisplay(id, false);
    });
    connect(this, &DDCutilPrivateSingleton::displaySlept, this, [this](const QString &id) {
        removeDisplay(id, true);
    });

    const DDCA_Status watchStatus = ddca_start_watch_displays(DDCA_Display_Event_Class(DDCA_EVENT_CLASS_ALL));
    if (watchStatus != DDCRC_OK) {
        qCWarning(POWERDEVIL) << "[DDCutilDetector]: Failed to watch display status:" << watchStatus << ddca_rc_desc(watchStatus)
                              << "- falling back to redetection after a display disappears";
        return;
    }
    m_displayWatchActive = true;
#endif
}

DDCutilPrivateSingleton::~DDCutilPrivateSingleton()
{
    if (m_noDdcutil) {
        return;
    }
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    if (m_displayWatchActive) {
        ddca_stop_watch_displays(false);
    }
    if (m_callbackRegistered) {
        ddca_unregister_display_status_callback(ddcaCallback);
    }
    disconnect(this, &DDCutilPrivateSingleton::displayAdded, this, &DDCutilPrivateSingleton::redetect);
    disconnect(this, &DDCutilPrivateSingleton::displayRemoved, this, nullptr);
    disconnect(this, &DDCutilPrivateSingleton::displaySlept, this, nullptr);
#endif
}

void DDCutilPrivateSingleton::detect()
{
    if (m_performedDetection || m_noDdcutil) {
        return;
    }
    m_performedDetection = true;
    m_sawUnreadyDisplay = false;

    qCDebug(POWERDEVIL) << "[DDCutilDetector]: Check for monitors using ddca_get_display_refs()...";
    // Inquire about detected monitors.
    DDCA_Display_Ref *displayRefs = nullptr;
    const DDCA_Status refsStatus = ddca_get_display_refs(false, &displayRefs);
    const auto freeDisplayRefs = qScopeGuard([displayRefs]() {
        std::free(displayRefs);
    });
    if (refsStatus != DDCRC_OK || displayRefs == nullptr) {
        qCWarning(POWERDEVIL) << "[DDCutilDetector]: ddca_get_display_refs failed:" << refsStatus;
        m_needsFallbackRedetect = true;
        scheduleFallbackRedetect();
        return;
    }

    int displayCount = 0;
    while (displayRefs[displayCount] != nullptr) {
        ++displayCount;
    }
    qCDebug(POWERDEVIL) << "[DDCutilDetector]:" << displayCount << "display(s) were detected";

    for (int i = 0; i < displayCount; ++i) {
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
        if (const DDCA_Status validateStatus = ddca_validate_display_ref(displayRefs[i], true /*require_not_asleep*/); validateStatus != DDCRC_OK) {
            qCDebug(POWERDEVIL) << "[DDCutilDetector]: Display ref" << i << "not ready:" << validateStatus << ddca_rc_desc(validateStatus);
            m_sawUnreadyDisplay = true;
            continue;
        }
#endif
        auto display = std::make_unique<DDCutilDisplay>(displayRefs[i], &m_openDisplayMutex);

        QString id = DDCutilDisplay::generatePathId(display->ioPath());
        if (id.isEmpty()) {
            qCWarning(POWERDEVIL) << "[DDCutilDetector]: Cannot generate ID for display with model name:" << display->label() << "- ignoring";
            continue;
        }
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: Created ID:" << id << "for display:" << display->label();

        // Now we'll keep it one way or another, make sure it disappears again if anything goes wrong.
        connect(display.get(), &DDCutilDisplay::supportsBrightnessChanged, this, [this, id](bool isSupported) {
            if (!isSupported) {
                removeDisplay(id, true);
            }
        });

        if (!display->supportsBrightness()) {
            qCWarning(POWERDEVIL) << "[DDCutilDetector]: Display" << display->label()
                                  << "does not seem to support brightness control - wait before retrying initialization";
            display->scheduleRetryInit();
            connect(display.get(), &DDCutilDisplay::retryInitFinished, this, [this, id](bool success) {
                auto displayNode = m_pendingDisplays.extract(id);
                if (success) {
                    if (!displayNode.empty()) {
                        m_displays.insert_or_assign(id, std::move(displayNode.mapped()));
                        if (m_pendingDisplays.empty() && !m_sawUnreadyDisplay) {
                            m_needsFallbackRedetect = false;
                            m_fallbackRedetectDelay = s_initialFallbackRedetectDelay;
                            m_fallbackRedetectTimer.stop();
                        }
                        Q_EMIT displaysChanged();
                    }
                } else {
                    m_needsFallbackRedetect = true;
                    scheduleFallbackRedetect();
                }
            });
            m_pendingDisplays.insert_or_assign(id, std::move(display));
            continue;
        }
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: Display supports Brightness, adding handle to list";

        m_pendingDisplays.erase(id);
        m_displays.insert_or_assign(id, std::move(display));
    }

    if (m_sawUnreadyDisplay || (!m_displayWatchActive && m_displays.empty() && m_pendingDisplays.empty())) {
        m_needsFallbackRedetect = true;
    } else if (m_pendingDisplays.empty() && (!m_displays.empty() || m_displayWatchActive)) {
        m_needsFallbackRedetect = false;
    }

    if (m_needsFallbackRedetect) {
        if (m_pendingDisplays.empty()) {
            scheduleFallbackRedetect();
        }
    } else {
        m_fallbackRedetectDelay = s_initialFallbackRedetectDelay;
        m_fallbackRedetectTimer.stop();
    }
}

const std::map<QString, std::unique_ptr<DDCutilDisplay>> &DDCutilPrivateSingleton::displays()
{
    return m_displays;
}

void DDCutilPrivateSingleton::redetect()
{
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    if (!m_performedDetection || m_noDdcutil) {
        return;
    }
    qCDebug(POWERDEVIL) << "[DDCutilDetector]: Screen configuration changed. Redetecting displays";

    const bool hadDisplays = !m_displays.empty();
    // Destroy existing displays (joining their worker threads) before ddca_redetect_displays()
    // invalidates libddcutil's display references.
    m_displays.clear();
    m_pendingDisplays.clear();

    if (ddca_redetect_displays() == DDCRC_OK) {
        m_performedDetection = false;
        detect();
    } else {
        qCCritical(POWERDEVIL) << "[DDCutilDetector]: Redetection failed";
        m_needsFallbackRedetect = true;
        scheduleFallbackRedetect();
    }

    if (!m_displays.empty() || hadDisplays) {
        Q_EMIT displaysChanged();
    }
#endif
}

void DDCutilPrivateSingleton::scheduleFallbackRedetect()
{
#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
    const bool needsRecovery = m_needsFallbackRedetect || (!m_displayWatchActive && m_displays.empty());
    if (!needsRecovery || m_noDdcutil || m_fallbackRedetectTimer.isActive()) {
        return;
    }

    qCWarning(POWERDEVIL) << "[DDCutilDetector]: Scheduling fallback display redetection in" << m_fallbackRedetectDelay.count() << "milliseconds";
    m_fallbackRedetectTimer.start(m_fallbackRedetectDelay);
    m_fallbackRedetectDelay = std::min(m_fallbackRedetectDelay * 2, s_maxFallbackRedetectDelay);
#endif
}

void DDCutilPrivateSingleton::onWakeupOrConfigChanged()
{
    if (!m_performedDetection || m_noDdcutil) {
        return;
    }

    for (const auto &[id, display] : m_displays) {
        display->retryDeferredWrite();
    }

    const bool needsRecovery = m_needsFallbackRedetect || (!m_displayWatchActive && m_displays.empty());
    if (!needsRecovery || !m_pendingDisplays.empty()) {
        return;
    }

    if (m_fallbackRedetectTimer.isActive() && std::chrono::milliseconds(m_fallbackRedetectTimer.remainingTime()) <= s_wakeRedetectDelay) {
        return;
    }

    qCDebug(POWERDEVIL) << "[DDCutilDetector]: Wakeup or display config change detected; scheduling DDC redetection in" << s_wakeRedetectDelay.count() << "ms";
    m_fallbackRedetectDelay = s_initialFallbackRedetectDelay;
    m_fallbackRedetectTimer.start(s_wakeRedetectDelay);
}

#if DDCUTIL_VERSION >= QT_VERSION_CHECK(2, 1, 0)
void DDCutilPrivateSingleton::displayStatusChanged(DDCA_Display_Status_Event &event)
{
    if (event.event_type == DDCA_EVENT_DISPLAY_CONNECTED) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: DDCA_EVENT_DISPLAY_CONNECTED signal arrived";
        Q_EMIT displayAdded();
    } else if (event.event_type == DDCA_EVENT_DISPLAY_DISCONNECTED) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: DDCA_EVENT_DISPLAY_DISCONNECTED signal arrived";
        Q_EMIT displayRemoved(DDCutilDisplay::generatePathId(event.io_path));
    } else if (event.event_type == DDCA_EVENT_DPMS_ASLEEP) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: DDCA_EVENT_DPMS_ASLEEP signal arrived";
        Q_EMIT displaySlept(DDCutilDisplay::generatePathId(event.io_path));
    } else if (event.event_type == DDCA_EVENT_DPMS_AWAKE) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: DDCA_EVENT_DPMS_AWAKE signal arrived";
        Q_EMIT displayAdded();
    } else if (event.event_type == DDCA_EVENT_DDC_ENABLED) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: DDCA_EVENT_DDC_ENABLED signal arrived";
        Q_EMIT displayAdded();
    }
}
#endif

void DDCutilPrivateSingleton::removeDisplay(const QString &id, bool scheduleRecovery)
{
    m_pendingDisplays.erase(id); // cancel any scheduled initialization retries
    if (scheduleRecovery) {
        m_needsFallbackRedetect = true;
    }

    if (auto deletedAfterEmit = m_displays.extract(id); !deletedAfterEmit.empty()) {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: Removing display" << id;
        Q_EMIT displaysChanged();
        scheduleFallbackRedetect();
    } else {
        qCDebug(POWERDEVIL) << "[DDCutilDetector]: Failed to remove display" << id;
        if (scheduleRecovery) {
            scheduleFallbackRedetect();
        }
    }
}
#endif

DDCutilDetector::DDCutilDetector(QObject *parent)
    : DisplayBrightnessDetector(parent)
{
}

DDCutilDetector::~DDCutilDetector()
{
}

void DDCutilDetector::detect()
{
#ifdef WITH_DDCUTIL
    bool isFirstDetectCall = connect(&DDCutilPrivateSingleton::instance(),
                                     &DDCutilPrivateSingleton::displaysChanged,
                                     this,
                                     &DisplayBrightnessDetector::displaysChanged,
                                     Qt::UniqueConnection);
    if (isFirstDetectCall) {
        DDCutilPrivateSingleton::instance().detect();
        if (!DDCutilPrivateSingleton::instance().displays().empty()) {
            Q_EMIT displaysChanged();
        }
    }
    Q_EMIT detectionFinished(!DDCutilPrivateSingleton::instance().displays().empty());
#else
    qCDebug(POWERDEVIL) << "[DDCutilDetector] compiled without DDC/CI support";
    Q_EMIT detectionFinished(false);
#endif
}

QList<DisplayBrightness *> DDCutilDetector::displays() const
{
    QList<DisplayBrightness *> result;
#ifdef WITH_DDCUTIL
    result.reserve(DDCutilPrivateSingleton::instance().displays().size());
    for (const auto &pair : DDCutilPrivateSingleton::instance().displays()) {
        result.append(pair.second.get());
    }
#endif
    return result;
}

#include "ddcutildetector.moc"
#include "moc_ddcutildetector.cpp"
