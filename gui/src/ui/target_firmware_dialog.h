// "Target Firmware" — which firmware's capacities the open document is sized
// against, and where to take them from: a PRODUCT (the CAN Triple 2.0 or the
// original CAN Triple, each as the firmware installed with this Manager, see
// bundled_firmware.h), the connected unit's report, a firmware image file, or
// this build's built-in numbers.
//
// It exists because the numbers stopped being constants. Every dialog's "at
// most n", the mapper's "table is full", which Calculations items are offered
// at all, and which of the CAN Triple 2.0's features the editors offer
// (target_features.h) now come from Configuration::capacity(), and a document
// built for a variant that holds 40 CRC8 rules has to be able to say so before
// that variant is on the cable. The dialog applies a choice immediately (it is
// an edit, saved with the file) and shows what the document uses against what
// the target holds. A choice the document no longer runs or fits on is asked
// about first, with the list (checkTargetChange, unit_target.h).
#pragma once

#include <QDialog>

#include <functional>

#include "../model/device_mapper.h"
#include "../protocol/capacity.h"
#include "../protocol/hardware.h"

class QLabel;
class QPushButton;
class QTableWidget;

namespace ct {

class Configuration;
class DeviceLink;

class TargetFirmwareDialog : public QDialog
{
    Q_OBJECT
public:
    explicit TargetFirmwareDialog(Configuration *config, DeviceLink *link,
                                  QWidget *parent = nullptr);

    // The mapping a change of target is judged with: the Send's own
    // (mapWithScript) in the application. mapToDevice until set.
    void setMapping(std::function<MappingResult(const Configuration &)> map);

private:
    void useProduct(BoardFamily family);
    void useConnectedDevice();
    void useFirmwareImage();
    void useBuiltIn();
    // Applies `capacity` to the document and refreshes the table. A target the
    // document would no longer run or fit on is asked about first, listing
    // what: false when the user keeps the old one. Never refuses outright —
    // shrinking a target is how a document is brought down to a smaller
    // variant, and the rows to cut are the user's choice.
    bool apply(const DeviceCapacity &capacity);
    void refresh();

    Configuration *m_config;
    DeviceLink *m_link;
    std::function<MappingResult(const Configuration &)> m_map;
    QLabel *m_targetLabel;
    QTableWidget *m_table;
    QPushButton *m_deviceButton;
};

} // namespace ct
