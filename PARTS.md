# Parts List

## Ordered

| Part | Role | Notes | Where to get it |
|---|---|---|---|
| M5Stack AtomS3 Lite | MCU | ESP32-S3, dual-core LX7 @240MHz, 512KB SRAM, 8MB flash, USB-C, Wi-Fi | [M5Stack official](https://shop.m5stack.com/products/atoms3-lite-esp32s3-dev-kit) · [Amazon](https://www.amazon.com/M5Stack-Official-AtomS3-ESP32-S3-Development/dp/B0D6S1LD1G) · [The Pi Hut](https://thepihut.com/products/atoms3-lite-esp32s3-dev-kit) · [RobotShop](https://www.robotshop.com/products/m5stack-atoms3-lite-esp32s3-dev-kit) |
| M5Stack Atomic RS485 Base | RS-485 transceiver | SP3485EE transceiver; officially compatible with AtomS3 Lite; has onboard DC-DC step-down (6-24V in) to power the Atom from the RS-485 connector's line voltage, *if* the motor supplies 12V on the R wire (unconfirmed on this Evo — see open items in CLAUDE.md); no onboard 120Ω termination (not needed for our short point-to-point run) | [M5Stack official](https://shop.m5stack.com/products/atomic-rs485-base) · [Amazon](https://www.amazon.com/M5Stack-Converter-Compatible-Atom-Matrix-Atom-Lite/dp/B0GZ4Z6Z7P) · [The Pi Hut](https://thepihut.com/products/atomic-rs485-base) · [RobotShop](https://www.robotshop.com/products/m5stack-atomic-rs485-base-ttl-rs485-converter-w-dc-voltage-regulator) |

## Still needed / TBD

| Part | Role | Notes | Where to get it |
|---|---|---|---|
| Connector/wiring harness to mate with the motor's Century Connect 4-wire connector (R/B/Y/G) | Physical hookup to the pump | Connector type on the motor side not yet identified — check the Evo install manual's connector spec or inspect the physical harness once hardware is on the bench | TBD — depends on identifying the connector type first |
| Multimeter | Bench verification | Needed for open item 1 in CLAUDE.md (confirm 12V on R wire before wiring the Atom in) | Generic part — any hardware store/Amazon; no specific model needed |
| USB-C cable | Programming/power during bench bring-up | For flashing the AtomS3 Lite and monitoring serial output while bench-testing Jandy frames | Generic part — any USB-C cable with data lines (not charge-only) |
| 12-24V PSU (fallback) | Power for the Atom | Only needed if the R wire does *not* carry 12V (multimeter check pending) — Atomic RS485 Base's onboard step-down would otherwise cover this | Hold off ordering until the multimeter check (open item 1) determines it's actually needed |
| Enclosure | Final installation | Outdoor/pool-equipment-pad environment — needs to be weatherproof; not selected yet, low priority until protocol bring-up (item 2 in CLAUDE.md) succeeds | Not selected yet |

## Explicitly not needed

- 120Ω termination resistor — point-to-point run (controller directly to one pump), too short to need it per the RS-485 base's own notes.

---
See CLAUDE.md "Open items / next steps" for what gates the TBD rows above.
