// Calculations > Tables — manages Configuration::tables: lookup tables of 1
// axis (X), 2 (X, Y) or 3 (X, Y, Z), of any size (lookup_table.h). Each table's
// output is a channel in the catalogue, typed in Edit Custom Channel, so it
// can be referenced by transmit rows, math, conditions, etc.
#pragma once

#include <QDialog>
#include <QList>

#include "../model/configuration.h"

class QPushButton;
class QTreeWidget;

namespace ct {

class TablesDialog : public QDialog
{
    Q_OBJECT
public:
    explicit TablesDialog(Configuration *config, QWidget *parent = nullptr);

private:
    void rebuild();
    void updateButtons();
    // New Table…: one button; the editor picks the shape.
    void onAdd();
    void onChange();
    // Invert…: a new table reading the selected one the other way round.
    void onInvert();
    void onRemove();
    // ↑ Move Up / ↓ Move Down: swaps the selected table with its neighbour and
    // follows it. Tables run in list order on a CAN Triple 2.0 from 2.0.12;
    // any other target runs its 1-axis tables before its 2-axis ones.
    void onMove(int delta);
    void commit();

    // Names other calcs/channels already own — a table output must not collide.
    QStringList reservedNames() const;
    // Every other table's output name, excluding the one being edited, so two
    // tables can't share an output channel.
    QStringList siblingOutputs(int exceptIdx) const;
    // This dialog's working tables as a patch over the document — they are not
    // written back until OK, so an axis picker needs this to tell a live
    // channel from a dangling one. See ConfigPatch.
    ConfigPatch liveView() const;
    // Why a table of `axes` axes cannot be one of this list on the target, or
    // empty when it can; table `except`'s own place counts as free.
    QString shapeRefusal(int axes, int except) const;

    Configuration *m_config;
    QList<LookupTable> m_tables;
    QList<QString> m_orig; // output names at open, for rename tracking
    // Each table's output channel as its editor's Edit Channel… left it, stored
    // into the catalogue by commit(); none where it was not used.
    QList<Channel> m_outDefs;
    // The channelRenamed listener, kept so commit() can drop it first: the
    // commit's own renameChannelReferences calls re-emit the signal, and the
    // handler rewriting m_orig mid-commit would stop the catalog sync from
    // removing the old-name channels. See commit().
    QMetaObject::Connection m_renameConnection;

    QTreeWidget *m_tree = nullptr;
    QPushButton *m_addButton = nullptr;
    QPushButton *m_changeButton = nullptr;
    QPushButton *m_invertButton = nullptr;
    QPushButton *m_removeButton = nullptr;
    QPushButton *m_upButton = nullptr;
    QPushButton *m_downButton = nullptr;
};

} // namespace ct
