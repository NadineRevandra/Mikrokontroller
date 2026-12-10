#pragma once

#include <stdint.h>

namespace VaultMonitor {
enum class Latch : uint8_t { Locked, Unlocked, Fault };
enum class Event : uint8_t { PinFailed, PinUnlock, EmergencyUnlock, Relocked, DoorAlert, ServoFault };

void begin(Latch latch, bool doorClosed, uint32_t failedAttempts);
void setState(Latch latch, bool doorClosed);
void record(Event event, uint32_t failedAttempts);
}
