// The document's channels: the user-created ones, saved in the .ct3 file, plus
// the DEVICE channels the firmware produces about itself, which are built in.
// Provides the search used by the Select Channel and Channel Editor dialogs
// ("temp eng oil" finds Engine Oil Temp; "set" finds CruiseSetSpeed).
#pragma once

#include <QList>
#include <QStringList>

#include "channel.h"

namespace ct {

class ChannelCatalog
{
public:
    ChannelCatalog();

    // Every channel the lists offer, sorted by name: the user channels, and the
    // device channels of the product this document is for (setForCanTriple2).
    QList<Channel> allChannels() const;
    QStringList categories() const;
    QList<Channel> channelsInCategory(const QString &category) const;
    Channel findByName(const QString &name) const; // invalid Channel if missing

    // channelLabel() for a channel known only by NAME — "Coolant Temp °C".
    // Most display sites hold a reference rather than the Channel itself, and
    // this is the one lookup they need. A name the catalogue does not know (a
    // dangling reference to a deleted channel) comes back unchanged rather than
    // blank, so a broken reference still reads as the name it is looking for.
    QString labelFor(const QString &name) const;

    // Any-order substring match: every typed word must appear somewhere in the
    // channel name (case-insensitive). Text carrying regex metacharacters is
    // used as a regular expression over the whole name instead.
    QList<Channel> search(const QString &text) const;
    static bool matchesSearch(const QString &channelName, const QString &searchText);

    void setUserChannels(const QList<Channel> &channels);
    QList<Channel> userChannels() const { return m_userChannels; }
    void addOrUpdateUserChannel(const Channel &c);
    void removeUserChannel(const QString &name);

    // The product the document is for, which decides the device channels
    // allChannels() and search() offer (deviceChannelsFor). The Configuration
    // keeps it in step with its target (Configuration::capacity()). findByName()
    // still finds every device channel, so a reference one of them already has
    // keeps its type, range and unit wherever it is shown.
    void setForCanTriple2(bool canTriple2) { m_forCanTriple2 = canTriple2; }
    bool forCanTriple2() const { return m_forCanTriple2; }

    // Device channels — produced by the firmware, not by anything in the
    // configuration. They are always present, cannot be created, edited or
    // deleted, and are not saved in the .ct3 (a document stores references to
    // them by name, the same as any other channel). "Device OnTime", seconds
    // since the unit powered up; ten CAN diagnostics per bus: the receive
    // and transmit error counters, the three bus-state flags, the accumulated
    // protocol-error count, the frame counts, an estimated bus load, and the
    // number of times the bus has been recovered from bus-off; and the MCU
    // health block: die temperature and analogue supply, their since-boot
    // excursions, and why the unit last reset (an enumerated value — the
    // catalogue carries the labels, Channel::enumLabels); the load block: frames
    // each bus received and lost, CPU load and loop time; and, from firmware
    // 1.0.15, frames each bus was asked to transmit and could not (the first
    // extended device channels, DEVCH_EXT_BASE onward).
    //
    // Every device channel the target's product publishes is mapped on a Send
    // whether the document reads it or not, so they are always live and always
    // visible in Monitor Channels. They are diagnostics: the moment you want
    // them is a bus fault, and that is the worst possible moment to find out
    // you had to have referenced them in advance. The cost is one channel slot
    // each plus 6 bytes each per tick on the value stream while a monitor is
    // open — see the reasoning in mapToDevice, which is where the allocation
    // happens. The ones only a CAN Triple 2.0 publishes (Channel::
    // canTriple2Only) cost a configuration for the original CAN Triple
    // nothing: it maps one only if it reads it, and the lists do not offer it.
    static const QList<Channel> &deviceChannels();
    // The device channels a configuration for that product maps and offers:
    // every one for a CAN Triple 2.0, all but the canTriple2Only ones for the
    // original CAN Triple.
    static QList<Channel> deviceChannelsFor(bool canTriple2);
    // Whether this name is a device channel, of either product. A name stays
    // reserved whatever the document's target: the target can change.
    static bool isDeviceChannel(const QString &name);
    static QString deviceOnTimeName(); // still named directly by the tests and the help text

    // The device channel published into wire_structs.h's DEVCH_* slot `id`, or
    // an invalid Channel if this build has no channel for it. The mapper's one
    // lookup: it walks the ids rather than the names, so a firmware slot that
    // gained a channel the GUI does not know about is skipped rather than
    // mis-assigned.
    static Channel deviceChannelById(int id);

    // Quantities available for user channels (Channel Type) and their display
    // units, in dropdown order. defaultUnitForQuantity() is the unit pre-selected
    // for a new channel of that quantity (not necessarily the first listed).
    static QStringList quantities();
    static QStringList unitsForQuantity(const QString &quantity);
    static QString defaultUnitForQuantity(const QString &quantity);
    // The quantity whose units list `unit`; "Unitless" for an empty unit or one
    // no quantity lists. Each listed unit belongs to one quantity, so a unit a
    // Get reads back from a CAN Triple 2.0 (phase 4, step 3b) brings its
    // quantity with it.
    static QString quantityOfUnit(const QString &unit);

private:
    QList<Channel> m_userChannels;
    // A new document's target, DeviceCapacity::builtIn(), is the original.
    bool m_forCanTriple2 = false;
};

} // namespace ct
