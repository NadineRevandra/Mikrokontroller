#include <Arduino.h>
#include <Wire.h>
#include <ESP32Servo.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Preferences.h>

#include "VaultMonitor.h"

using VaultMonitor::Event;
using VaultMonitor::Latch;

constexpr uint8_t rowPins[] = {23, 22, 21, 19};  // J2 pins 1-4
constexpr uint8_t colPins[] = {18, 17, 16, 4};   // J2 pins 5-8
constexpr char keys[4][4] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'}
};
constexpr uint32_t debounceMs = 25;
constexpr uint8_t okLedPin = 33;
constexpr uint8_t denyLedPin = 13;
constexpr uint8_t buzzerPin = 32;
constexpr uint8_t doorSensorPin = 26;
constexpr uint8_t doorClosedLevel = LOW; // Reed switch closes to GND.
constexpr uint32_t doorBeepMs = 300;

constexpr uint8_t servoPin = 27;
constexpr int lockedAngle = 0;
constexpr int unlockedAngle = 65;
constexpr uint32_t unlockMs = 5000;
constexpr uint32_t doorRelockDelayMs = 2000;
constexpr uint32_t entryTimeoutMs = 15000;
constexpr uint32_t denyLedMs = 2000;
constexpr uint8_t maxConsecutiveFailures = 5;
constexpr uint32_t cooldownMs = 30000;
constexpr char passcode[] = "20506";
constexpr size_t pinLength = sizeof(passcode) - 1;

// These enable the keypad behaviors from the bench sketch.
constexpr bool enableKeypadEmergency = true;
constexpr bool showPinDigits = true;

Servo servo;
Preferences preferences;
bool preferencesReady = false;
Latch latchState = Latch::Fault;
char entered[sizeof(passcode)] = {};
uint8_t digitCount = 0;
uint32_t lastDigitAt = 0;
uint32_t unlockedAt = 0;
uint32_t failedAttempts = 0;
uint8_t consecutiveFailures = 0;
bool cooldownActive = false;
uint32_t cooldownAt = 0;
bool denyLedActive = false;
uint32_t denyLedAt = 0;

bool doorCandidate = false;
bool doorClosed = false;
uint32_t doorChangedAt = 0;
uint32_t doorClosedAt = 0;
bool doorBeeping = false;

constexpr int oledSda = 25;
constexpr int oledScl = 14;
Adafruit_SSD1306 oled(128, 64, &Wire, -1, 100000, 100000);
bool oledReady = false;

void showStatus(const char* status, const char* digits = nullptr) {
    if (!oledReady) return;
    oled.clearDisplay();
    oled.setTextColor(SSD1306_WHITE);
    oled.setTextSize(1);
    oled.setCursor(0, 0);
    oled.println("MIKON Vault");
    oled.setCursor(0, 18);
    oled.setTextSize(2);
    oled.println(status);
    if (digits && digits[0] != '\0') {
        oled.setCursor(0, 44);
        oled.print(digits);
    }
    oled.display();
}

void setupOled() {
    if (Wire.begin(oledSda, oledScl, 100000)) {
        const uint8_t addresses[] = {0x3C, 0x3D};
        for (uint8_t address : addresses) {
            Wire.beginTransmission(address);
            if (Wire.endTransmission() == 0 &&
                oled.begin(SSD1306_SWITCHCAPVCC, address, false, false)) {
                oledReady = true;
                Serial.printf("OLED responding at 0x%02X\n", unsigned(address));
                return;
            }
        }
    }
    Serial.println("OLED unavailable. Check SDA GPIO25, SCL GPIO14, 3V3 and GND.");
}

uint16_t scanKeypad() {
    uint16_t pressed = 0;
    for (uint8_t row = 0; row < 4; ++row) {
        // Drive just one row low. Other rows remain high-impedance.
        digitalWrite(rowPins[row], LOW);
        pinMode(rowPins[row], OUTPUT);
        delayMicroseconds(30);
        for (uint8_t col = 0; col < 4; ++col) {
            if (digitalRead(colPins[col]) == LOW) {
                pressed |= uint16_t(1) << (4 * row + col);
            }
        }
        pinMode(rowPins[row], INPUT);
    }
    return pressed;
}

void clearPin() {
    memset(entered, 0, sizeof(entered));
    digitCount = 0;
}

void showIdle() {
    if (cooldownActive) showStatus("Wait 30s");
    else if (latchState == Latch::Fault) showStatus("Servo error");
    else if (latchState == Latch::Unlocked) showStatus("Unlocked");
    else showStatus("Enter PIN");
}

void showPinProgress() {
    if (showPinDigits) {
        showStatus("Enter PIN", entered);
    } else {
        char masked[sizeof(entered)] = {};
        memset(masked, '*', digitCount);
        showStatus("Enter PIN", masked);
    }
}

void unlockVault(Event event, uint32_t now) {
    if (!servo.attached()) {
        showStatus("Servo error");
        VaultMonitor::record(Event::ServoFault, failedAttempts);
        return;
    }
    servo.write(unlockedAngle);
    latchState = Latch::Unlocked;
    unlockedAt = now;
    denyLedActive = false;
    digitalWrite(denyLedPin, LOW);
    digitalWrite(okLedPin, HIGH);
    VaultMonitor::setState(latchState, doorClosed);
    VaultMonitor::record(event, failedAttempts);
    showStatus(event == Event::EmergencyUnlock ? "Emergency" : "Unlocked");
}

void handleKey(char key, uint32_t now) {
    if (key == 'D' && enableKeypadEmergency) {
        clearPin();
        unlockVault(Event::EmergencyUnlock, now);
        return;
    }
    if (cooldownActive) return;
    if (key == '*') {
        clearPin();
        showIdle();
        return;
    }
    if (key < '0' || key > '9') return;

    entered[digitCount++] = key;
    lastDigitAt = now;
    if (digitCount < pinLength) {
        showPinProgress();
        return;
    }
    const bool correct = memcmp(entered, passcode, pinLength) == 0;
    clearPin();
    if (correct) {
        consecutiveFailures = 0;
        unlockVault(Event::PinUnlock, now);
        return;
    }

    if (failedAttempts < INT32_MAX) {
        ++failedAttempts;
        if (preferencesReady && preferences.putUInt("failed", failedAttempts) != sizeof(failedAttempts)) {
            Serial.println("Failed-attempt count could not be saved to flash.");
        }
    }
    ++consecutiveFailures;
    if (consecutiveFailures >= maxConsecutiveFailures) {
        cooldownActive = true;
        cooldownAt = now;
    }
    denyLedAt = now;
    denyLedActive = true;
    digitalWrite(denyLedPin, HIGH);
    VaultMonitor::record(Event::PinFailed, failedAttempts);
    showStatus(cooldownActive ? "Wait 30s" : "Denied");
}

void updateKeypad(uint32_t now) {
    static uint16_t pending = 0;
    static uint16_t stable = 0;
    static uint32_t changedAt = 0;
    const uint16_t pressed = scanKeypad();

    if (pressed != pending) {
        pending = pressed;
        changedAt = now;
    }
    if (pending == stable || now - changedAt < debounceMs) return;
    const bool freshPress = stable == 0;
    stable = pending;
    if (!freshPress || stable == 0 || (stable & (stable - 1)) != 0) return;

    uint8_t index = 0;
    while ((stable & (uint16_t(1) << index)) == 0) ++index;
    handleKey(keys[index / 4][index % 4], now);
}

void updateDoor(uint32_t now) {
    const bool rawClosed = digitalRead(doorSensorPin) == doorClosedLevel;
    if (rawClosed != doorCandidate) {
        doorCandidate = rawClosed;
        doorChangedAt = now;
    }
    if (doorCandidate != doorClosed && now - doorChangedAt >= debounceMs) {
        doorClosed = doorCandidate;
        VaultMonitor::setState(latchState, doorClosed);
        Serial.println(doorClosed ? "Door closed" : "Door open");
        if (doorClosed) {
            doorClosedAt = now;
            doorBeeping = true;
        } else if (latchState == Latch::Locked) {
            VaultMonitor::record(Event::DoorAlert, failedAttempts);
        }
    }
    if (doorBeeping && now - doorClosedAt >= doorBeepMs) doorBeeping = false;
    digitalWrite(buzzerPin, doorBeeping ? HIGH : LOW);

    if (latchState == Latch::Unlocked && rawClosed && doorClosed &&
        now - unlockedAt >= unlockMs && now - doorClosedAt >= doorRelockDelayMs) {
        servo.write(lockedAngle);
        latchState = Latch::Locked;
        digitalWrite(okLedPin, LOW);
        VaultMonitor::setState(latchState, doorClosed);
        VaultMonitor::record(Event::Relocked, failedAttempts);
        if (digitCount == 0) showIdle();
    }
}

void setup() {
    Serial.begin(115200);
    pinMode(buzzerPin, OUTPUT);
    pinMode(okLedPin, OUTPUT);
    pinMode(denyLedPin, OUTPUT);
    digitalWrite(buzzerPin, LOW);
    digitalWrite(okLedPin, LOW);
    digitalWrite(denyLedPin, LOW);
    pinMode(doorSensorPin, INPUT_PULLUP);
    for (uint8_t pin : rowPins) pinMode(pin, INPUT);
    for (uint8_t pin : colPins) pinMode(pin, INPUT_PULLUP);
    setupOled();

    preferencesReady = preferences.begin("mikon-vault", false);
    if (preferencesReady) failedAttempts = preferences.getUInt("failed", 0);
    else Serial.println("Flash count unavailable. Failed attempts are counted in RAM.");

    delay(debounceMs);
    doorCandidate = doorClosed = digitalRead(doorSensorPin) == doorClosedLevel;
    doorChangedAt = doorClosedAt = unlockedAt = millis();
    servo.setPeriodHertz(50);
    servo.attach(servoPin);
    if (servo.attached()) {
        latchState = doorClosed ? Latch::Locked : Latch::Unlocked;
        servo.write(doorClosed ? lockedAngle : unlockedAngle);
        digitalWrite(okLedPin, doorClosed ? LOW : HIGH);
    }
    showIdle();
    Serial.println("MIKON Vault. Enter five digits, or press * to clear.");
    VaultMonitor::begin(latchState, doorClosed, failedAttempts);
    if (latchState == Latch::Fault) VaultMonitor::record(Event::ServoFault, failedAttempts);
}

void loop() {
    const uint32_t now = millis();
    if (cooldownActive && now - cooldownAt >= cooldownMs) {
        cooldownActive = false;
        consecutiveFailures = 0;
        showIdle();
    }
    if (digitCount != 0 && now - lastDigitAt >= entryTimeoutMs) {
        clearPin();
        showIdle();
    }
    if (denyLedActive && now - denyLedAt >= denyLedMs) {
        denyLedActive = false;
        digitalWrite(denyLedPin, LOW);
    }
    updateDoor(now);
    updateKeypad(now);
    delay(5);
}