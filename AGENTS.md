# Project working rules

- The product target is ESP RainMaker only. Do not add or retain an external MQTT cloud path in the release firmware.
- Keep the Arduino framework and PlatformIO. Do not migrate to ESP-IDF unless a specific technical blocker is demonstrated.
- Prefer the latest stable PlatformIO/Arduino-ESP32/RainMaker versions that are mutually compatible with this ESP32 target. Pin exact versions in the project, check release compatibility, and build before adopting an upgrade; do not use prereleases for production without a specific need.
- Continue cleanup in the active/new firmware sketch (`src/main.cpp`): remove code and dependencies that are outside the ESP RainMaker product requirements, while preserving required relay, provisioning, and recovery behavior. Keep the original sketch under `backup/original_firmware/` unchanged as a reference; compare any newer user-provided sketch against the active source before migrating needed changes.
- The original sketch is preserved at `backup/original_firmware/Arun_19-04-2026-new-code.ino`. Do not overwrite it.
- Proceed autonomously with read-only inspection, local documentation, builds, and other reversible workspace changes. Do not ask again for information already present in this repository or session.
- Do not flash, erase, factory-reset, or otherwise write to the device unless the user explicitly requests that device operation. Builds are fine.
- Keep the existing relay and switch GPIO assignments unchanged unless hardware evidence requires a separately documented decision.
- Record which facts come from source, live hardware queries, archived build artifacts, and inference. Never describe an unrun test as passed.
- Before asking the user for input, inspect the repository and available tools and complete independent work. Ask only for information or authorization that is genuinely required and not already granted.

## Confirmed hardware and environment

- User identifies the board as ESP32 DevKit V1.
- Read-only esptool query over COM3 confirmed ESP32-D0WD-V3 revision 3.1 and 4 MB SPI flash.
- Classic ESP32 internal SRAM is 520 KB; runtime free heap and PSRAM presence remain unmeasured/unconfirmed.
- PlatformIO Core 6.2.0 is installed under the user profile; COM3 is a Silicon Labs CP210x.

