#include "VaultMonitor.h"

#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#if __has_include("VaultSecrets.h")
#include "VaultSecrets.h"
#else
#include "VaultSecrets.example.h"
#endif

#include <BlynkSimpleEsp32_SSL.h>

namespace VaultMonitor {
namespace {
constexpr time_t earliestValidTime = 1767225600; // 2026-01-01 UTC.
constexpr time_t jakartaOffset = 7 * 60 * 60;
constexpr uint32_t retryMs = 15000;
constexpr uint32_t snapshotIntervalMs = 250;
constexpr uint32_t eventIntervalMs = 1200;

struct Timestamp {
    time_t utc = 0;
    int64_t uptimeSeconds = -1;
};

struct EventRecord {
    Event type = Event::PinFailed;
    Timestamp stamp;
    uint32_t failedAttempts = 0;
};

struct Snapshot {
    Latch latch = Latch::Fault;
    bool doorClosed = false;
    uint32_t failedAttempts = 0;
    uint32_t droppedEvents = 0;
    uint32_t version = 0;
    Timestamp lastUnlock;
    Timestamp lastFailure;
    Timestamp lastLock;
    EventRecord lastEvent;
};

Snapshot current;
QueueHandle_t snapshots = nullptr;
QueueHandle_t events = nullptr;

const char* eventCode(Event event) {
    switch (event) {
        case Event::PinFailed:       return "pin_failed";
        case Event::PinUnlock:       return "vault_unlocked";
        case Event::EmergencyUnlock: return "emergency_unlock";
        case Event::Relocked:        return "vault_locked";
        case Event::DoorAlert:       return "door_alert";
        case Event::ServoFault:      return "servo_fault";
    }
    return "";
}

const char* eventLabel(Event event) {
    switch (event) {
        case Event::PinFailed:       return "Incorrect PIN";
        case Event::PinUnlock:       return "Unlock commanded by valid PIN";
        case Event::EmergencyUnlock: return "Unlock commanded by keypad D override";
        case Event::Relocked:        return "Lock commanded";
        case Event::DoorAlert:       return "Door opened while commanded locked";
        case Event::ServoFault:      return "Servo PWM initialization failed";
    }
    return "Unknown event";
}

Timestamp timestampNow() {
    return {time(nullptr), esp_timer_get_time() / 1000000};
}

void formatTime(const Timestamp& stamp, char* out, size_t size) {
    if (stamp.uptimeSeconds < 0) {
        snprintf(out, size, "No record this boot");
        return;
    }
    time_t utc = stamp.utc;
    const bool estimated = utc < earliestValidTime;
    if (estimated) {
        const time_t now = time(nullptr);
        if (now < earliestValidTime) {
            snprintf(out, size, "Unsynced, %lld s after boot",
                     static_cast<long long>(stamp.uptimeSeconds));
            return;
        }
        utc = now - (esp_timer_get_time() / 1000000 - stamp.uptimeSeconds);
    }
    const time_t jakarta = utc + jakartaOffset;
    struct tm local {};
    gmtime_r(&jakarta, &local);
    char formatted[32];
    strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S", &local);
    snprintf(out, size, "%s%s WIB", estimated ? "~" : "", formatted);
}

void formatEvent(const EventRecord& event, char* out, size_t size) {
    if (event.stamp.uptimeSeconds < 0) {
        snprintf(out, size, "No event this boot");
        return;
    }
    char stamp[64];
    formatTime(event.stamp, stamp, sizeof(stamp));
    if (event.type == Event::PinFailed) {
        snprintf(out, size, "%s #%lu | %s", eventLabel(event.type),
                 static_cast<unsigned long>(event.failedAttempts), stamp);
    } else {
        snprintf(out, size, "%s | %s", eventLabel(event.type), stamp);
    }
}

void queueSnapshot() {
    ++current.version;
    if (snapshots) xQueueOverwrite(snapshots, &current);
}

void sendSnapshot(const Snapshot& snapshot) {
    char text[128];
    Blynk.virtualWrite(V0, static_cast<int>(snapshot.latch));
    Blynk.virtualWrite(V1, snapshot.doorClosed ? 0 : 1);
    Blynk.virtualWrite(V2, snapshot.failedAttempts);
    formatTime(snapshot.lastUnlock, text, sizeof(text));
    Blynk.virtualWrite(V3, text);
    formatTime(snapshot.lastFailure, text, sizeof(text));
    Blynk.virtualWrite(V4, text);
    formatEvent(snapshot.lastEvent, text, sizeof(text));
    Blynk.virtualWrite(V5, text);
    Blynk.virtualWrite(V6, snapshot.droppedEvents);
    formatTime(snapshot.lastLock, text, sizeof(text));
    Blynk.virtualWrite(V7, text);
}

void cloudTask(void*) {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid, wifiPassword);
    Blynk.config(BLYNK_AUTH_TOKEN);

    bool timeStarted = false;
    bool wasOnline = false;
    uint32_t lastWifiReport = millis();
    uint32_t lastConnectAttempt = millis() - retryMs;
    uint32_t lastPublish = millis() - snapshotIntervalMs;
    uint32_t lastEvent = millis() - eventIntervalMs;
    uint32_t publishedVersion = 0;

    for (;;) {
        const uint32_t now = millis();
        const wl_status_t wifiStatus = WiFi.status();
        if (wifiStatus != WL_CONNECTED) {
            if (Blynk.connected()) Blynk.disconnect();
            wasOnline = false;
            if (now - lastWifiReport >= retryMs) {
                lastWifiReport = now;
                Serial.printf("Wi-Fi not connected (status %d)\n", static_cast<int>(wifiStatus));
            }
        } else {
            if (!timeStarted) {
                timeStarted = true;
                Serial.println("Wi-Fi connected. Synchronizing time for Blynk.");
                configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
            }
            if (!Blynk.connected() && time(nullptr) >= earliestValidTime &&
                now - lastConnectAttempt >= retryMs) {
                lastConnectAttempt = now;
                Blynk.connect(1500);
            }
            if (Blynk.connected()) {
                Blynk.run();
            }
            if (Blynk.connected()) {
                Snapshot latest;
                const bool firstPublish = !wasOnline;
                if (xQueuePeek(snapshots, &latest, 0) == pdTRUE &&
                    (firstPublish || (latest.version != publishedVersion &&
                                      now - lastPublish >= snapshotIntervalMs))) {
                    sendSnapshot(latest);
                    if (Blynk.connected()) {
                        publishedVersion = latest.version;
                        lastPublish = now;
                        if (firstPublish) Serial.println("Blynk monitoring online");
                        wasOnline = true;
                    }
                }

                EventRecord event;
                if (Blynk.connected() && now - lastEvent >= eventIntervalMs &&
                    xQueuePeek(events, &event, 0) == pdTRUE) {
                    char description[128];
                    formatEvent(event, description, sizeof(description));
                    Blynk.logEvent(eventCode(event.type), description);
                    if (Blynk.connected()) xQueueReceive(events, &event, 0);
                    lastEvent = now;
                }
            }
            if (!Blynk.connected()) wasOnline = false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
}

void begin(Latch latch, bool doorClosed, uint32_t failedAttempts) {
    current.latch = latch;
    current.doorClosed = doorClosed;
    current.failedAttempts = failedAttempts;
    if (latch == Latch::Locked) current.lastLock = timestampNow();

    if (!wifiSsid[0] || strcmp(wifiSsid, "REPLACE_ME") == 0 ||
        strcmp(BLYNK_TEMPLATE_ID, "TMPL_REPLACE_ME") == 0 ||
        !BLYNK_AUTH_TOKEN[0] || strcmp(BLYNK_AUTH_TOKEN, "REPLACE_ME") == 0) {
        Serial.println("Blynk disabled. Fill in VaultSecrets.h to enable it.");
        return;
    }
    snapshots = xQueueCreate(1, sizeof(Snapshot));
    events = xQueueCreate(32, sizeof(EventRecord));
    if (snapshots && events) {
        queueSnapshot();
        if (xTaskCreatePinnedToCore(cloudTask, "vault-cloud", 10240, nullptr, 1, nullptr, 0) == pdPASS) {
            return;
        }
    }
    if (snapshots) vQueueDelete(snapshots);
    if (events) vQueueDelete(events);
    snapshots = nullptr;
    events = nullptr;
    Serial.println("Blynk task could not start. Local control remains active.");
}

void setState(Latch latch, bool doorClosed) {
    if (current.latch == latch && current.doorClosed == doorClosed) return;
    current.latch = latch;
    current.doorClosed = doorClosed;
    queueSnapshot();
}

void record(Event event, uint32_t failedAttempts) {
    const Timestamp stamp = timestampNow();
    current.lastEvent = {event, stamp, failedAttempts};
    current.failedAttempts = failedAttempts;
    if (event == Event::PinUnlock || event == Event::EmergencyUnlock) current.lastUnlock = stamp;
    if (event == Event::PinFailed) current.lastFailure = stamp;
    if (event == Event::Relocked) current.lastLock = stamp;
    if (events && xQueueSend(events, &current.lastEvent, 0) != pdTRUE) {
        if (current.droppedEvents < INT32_MAX) ++current.droppedEvents;
        Serial.println("Blynk event queue full; event was not queued.");
    }
    queueSnapshot();
    Serial.println(eventLabel(event));
}
}
