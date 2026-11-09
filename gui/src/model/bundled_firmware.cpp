#include "bundled_firmware.h"

#include <QDir>
#include <QFileInfo>

#include "../protocol/firmware_image.h"
#include "user_paths.h"

namespace ct {

std::optional<BundledTarget> newestTargetIn(const QString &directory, BoardFamily family,
                                            QString *why)
{
    const QString product = boardFamilyName(family);
    const QDir dir(directory);
    std::optional<FirmwareImage> best;
    QString bestPath;
    if (dir.exists()) {
        for (const QFileInfo &file :
             dir.entryInfoList({QStringLiteral("*.ctf")}, QDir::Files, QDir::Name)) {
            // load() runs the bootloader's own checks, so a damaged or foreign
            // file is passed over rather than planned for.
            QString error;
            std::optional<FirmwareImage> image = FirmwareImage::load(file.filePath(), &error);
            if (!image || image->family() != family)
                continue;
            const FwImageHeader &h = image->header();
            if (best && best->compareVersion(h.fw_version_major, h.fw_version_minor,
                                             h.fw_version_patch) >= 0)
                continue;
            best = std::move(image);
            bestPath = file.filePath();
        }
    }
    if (!best) {
        if (why)
            *why = QStringLiteral("No %1 firmware was installed with this Device Manager (none "
                                  "in %2).")
                       .arg(product, QDir::toNativeSeparators(directory));
        return std::nullopt;
    }

    BundledTarget out;
    out.path = bestPath;
    out.version = best->versionString();
    if (best->capacity()) {
        out.capacity = *best->capacity();
    } else {
        // An image from before the capacity block holds the built-in numbers.
        out.capacity = DeviceCapacity::builtIn();
        out.capacity.reported = true;
    }
    out.capacity.firmware = out.version;
    out.capacity.label =
        QStringLiteral("%1 (firmware %2)").arg(QFileInfo(bestPath).fileName(), out.version);
    return out;
}

std::optional<BundledTarget> bundledTarget(BoardFamily family, QString *why)
{
    const QString directory = (family == BoardFamily::CanTriple2) ? firmwareImagesDirectoryV2()
                                                                   : firmwareImagesDirectory();
    return newestTargetIn(directory, family, why);
}

std::optional<DeviceCapacity> productTarget(BoardFamily family, QString *why)
{
    if (const std::optional<BundledTarget> bundled = bundledTarget(family, why))
        return bundled->capacity;
    if (family == BoardFamily::CanTriple)
        return DeviceCapacity::builtIn();
    return std::nullopt;
}

} // namespace ct
