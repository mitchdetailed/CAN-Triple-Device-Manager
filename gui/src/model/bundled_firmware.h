// The firmware installed with this Device Manager, as targets for a document.
//
// The installer puts each board's firmware beside the program (user_paths.h):
// the CAN Triple's in {app}\Firmware, the CAN Triple 2.0's one folder down. A
// document made for a product (File > New, the start page, the product buttons
// in File > Target Firmware) is sized and gated by that image's capacity block,
// so the firmware this Manager would install is the one it plans for. A build
// no installer ran has no Firmware folder; productTarget() says what a New gets
// then.
#pragma once

#include <QString>

#include <optional>

#include "../protocol/capacity.h"
#include "../protocol/hardware.h"

namespace ct {

struct BundledTarget {
    QString path;            // the .ctf
    QString version;         // "2.0.11"
    DeviceCapacity capacity; // the image's, labelled as Choose Firmware Image labels it
};

// The newest valid image for `family` directly in `directory`, not below it:
// the CAN Triple's variants, in Variants\, are not its standard firmware.
// nullopt, with *why saying so, when there is none.
std::optional<BundledTarget> newestTargetIn(const QString &directory, BoardFamily family,
                                            QString *why = nullptr);

// The firmware for `family` installed with this program.
std::optional<BundledTarget> bundledTarget(BoardFamily family, QString *why = nullptr);

// The target a new document for `family` starts with: the installed
// firmware's. Without that, the CAN Triple's is this program's built-in numbers,
// which are its standard firmware's tables, and the CAN Triple 2.0 has none:
// nullopt, with *why saying so.
std::optional<DeviceCapacity> productTarget(BoardFamily family, QString *why = nullptr);

} // namespace ct
