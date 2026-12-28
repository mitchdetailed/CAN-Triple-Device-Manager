# CAN Triple

[![build](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/actions/workflows/build.yml/badge.svg)](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/actions/workflows/build.yml)

**A three-bus CAN gateway and calculation computer**, configured from Windows
with the **Minton Performance Device Manager** — build messages and channels, add math,
user conditions, counters, timers and lookup tables, transmit cyclically or on a
condition, watch everything live, and program it into the device over a single
USB cable or a CAN-to-USB adapter.

## Download

**[⬇ Download the latest installer](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/releases/latest/download/MintonPerformanceDeviceManager-Setup_Windows_x64.exe)**
— Windows 10/11, 64-bit. That link always fetches the current release; the
[releases page](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/releases)
has the notes for each one, and the earlier installers.

> **Already have a CAN Triple on its original firmware (1.0.16 or earlier)?**
> Version 1.4.2 can't configure it until you convert it once, which erases the
> unit. Read the [release notes](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/releases/latest)
> first, or stay on [version 1.3.0](https://github.com/mitchdetailed/CAN-Triple-Device-Manager/releases/tag/v1.3.0).

One Setup installs everything:

| | |
|---|---|
| **Minton Performance Device Manager** | the configuration software |
| **USB drivers** | installed automatically — the device just works when plugged in |
| **Firmware** | the matching firmware release, ready to install from the app |
| **Initial programming tool** | puts the firmware on a factory-fresh board over the same USB cable — and brings back an unresponsive one |

> **Windows SmartScreen:** the installer is not yet code-signed, so the first
> run may show *"Windows protected your PC"* with an unknown publisher. Click
> **More info**, then **Run anyway**. The warning is about the missing
> signature, not the software.

## Getting started

1. Run the installer, then plug the CAN Triple in over USB.
2. Open **Minton Performance Device Manager**, choose **Online → Connect…**,
   pick the CAN Triple and click **Connect**.
3. Press **F1** and follow Getting Started — from first connection to seeing
   live values.

New board fresh from the factory? Run **CAN Triple Initial Programming Tool**
(in the Start Menu) once — it installs the bootloader and a starting firmware
directly over USB. That firmware is just the starting point: pick and install
the firmware you actually want from inside the Manager
(**Online → Update Firmware…**), which is also where every later update
happens.

## Documentation

The manual for version 1.4.2 is built into the program (**F1**). The manual in
**[docs/](docs/README.md)** is for version 1.3.0. Highlights:

- **[Getting Started](docs/getting-started.md)** — first session, end to end
- **[Messages & Sections](docs/communications.md)** — buses, messages, channels
- **[Math Channels & Calculations](docs/math-channels.md)** — the on-device calculations
- **[Order & Timing of Operations](docs/engine.md)** — exactly what runs when, and how often
- **[Updating Firmware](docs/firmware-update.md)** — updates, recovery, and why an update can't brick the unit
- **[Troubleshooting](docs/troubleshooting.md)**

## Building from source

The **Device Manager is open source**. This repository holds the complete
source of version 1.3.0; the source of 1.4.2 is not published here yet:

- **[gui/](gui/README.md)** — the Device Manager (Qt 6 / C++, CMake). Build
  instructions in its README. A fresh clone builds as-is; the release
  packaging targets (`deploy`, `installer`) are the one part that needs
  files this repository does not carry.

The device **firmware and bootloader are not open source**. They ship in
**[firmware/](firmware/README.md)** as ready-to-install binaries — the same
files the installer carries — together with the prebuilt device-core library
the Manager links (the device's own image validator and script VM, which is
what makes a fresh clone build as-is); that folder's README says exactly what
is what.

## License

The Device Manager application is **MIT** — see
[gui/COPYING](gui/COPYING). Third-party notices for what the installer
bundles (Qt 6, the MinGW runtime, OpenOCD, the ST-Link drivers) are in
[gui/installer/THIRD-PARTY-NOTICES.txt](gui/installer/THIRD-PARTY-NOTICES.txt).

The CAN Triple **firmware and bootloader binaries** are © Minton Performance,
all rights reserved — provided for use with CAN Triple hardware, and
redistributable unmodified alongside the Device Manager.
