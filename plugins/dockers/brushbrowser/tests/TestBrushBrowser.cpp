/*
 *  SPDX-FileCopyrightText: 2026
 *  SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include "../BrushBrowserStore.h"
#include "../PresetDiffDialog.h"

class TestBrushBrowser : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void testSeedSaveLoadAndNaturalSort()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("brushes.json"));

        BrushBrowserStore s(path);
        const int added = s.seedInitial({QStringLiteral("Ink 10"), QStringLiteral("Ink 2"),
                                         QStringLiteral("Airbrush"), QStringLiteral("Ink 2")});
        QCOMPARE(added, 3);
        const QStringList children = s.childrenOf(BrushBrowserStore::kRootId);
        QCOMPARE(children.size(), 3);
        QCOMPARE(s.displayLabel(children[0]), QStringLiteral("Airbrush"));
        QCOMPARE(s.displayLabel(children[1]), QStringLiteral("Ink 2"));
        QCOMPARE(s.displayLabel(children[2]), QStringLiteral("Ink 10"));

        QVERIFY(s.save());

        BrushBrowserStore s2(path);
        QVERIFY(s2.load());
        const QStringList c2 = s2.childrenOf(BrushBrowserStore::kRootId);
        QCOMPARE(c2.size(), 3);
        QCOMPARE(s2.displayLabel(c2[0]), QStringLiteral("Airbrush"));
        QCOMPARE(s2.displayLabel(c2[1]), QStringLiteral("Ink 2"));
        QCOMPARE(s2.displayLabel(c2[2]), QStringLiteral("Ink 10"));
    }

    void testHotkeysUnifiedUndoAndSearch()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("hotkeys.json"));

        BrushBrowserStore s(path);
        s.seedInitial({QStringLiteral("Ink Pen"), QStringLiteral("Soft Air"), QStringLiteral("Warp Move")});

        // Slot code sanity checks
        QCOMPARE(BrushBrowserStore::slotCode(0), QStringLiteral("0N1"));
        QCOMPARE(BrushBrowserStore::slotCode(2), QStringLiteral("0N3"));
        QCOMPARE(BrushBrowserStore::slotCode(3), QStringLiteral("0C1"));
        QCOMPARE(BrushBrowserStore::slotCode(6), QStringLiteral("0S1"));
        QCOMPARE(BrushBrowserStore::slotCode(27), QStringLiteral("3N1"));
        QCOMPARE(BrushBrowserStore::slotCode(62), QStringLiteral("6S3"));
        QCOMPARE(BrushBrowserStore::bankActionName(3, 1), QStringLiteral("hotkey_brush_3_c"));

        // Assign + swap + batch assign + unified undo/redo
        QVERIFY(s.setHotkeySlot(27, QStringLiteral("Ink Pen")));
        QCOMPARE(s.hotkeySlot(27), QStringLiteral("Ink Pen"));
        QCOMPARE(s.slotsForPreset(QStringLiteral("Ink Pen")), QVector<int>({27}));

        // Search by UHK code finds the brush!
        const QStringList hits = s.searchNodes(QStringLiteral("3N1"));
        QCOMPARE(hits.size(), 1);
        QCOMPARE(s.displayLabel(hits[0]), QStringLiteral("Ink Pen"));

        // Swap slots in 1 undo step
        QVERIFY(s.setHotkeySlot(28, QStringLiteral("Soft Air")));
        QVERIFY(s.swapHotkeySlots(27, 28));
        QCOMPARE(s.hotkeySlot(27), QStringLiteral("Soft Air"));
        QCOMPARE(s.hotkeySlot(28), QStringLiteral("Ink Pen"));

        QVERIFY(s.undo());
        QCOMPARE(s.hotkeySlot(27), QStringLiteral("Ink Pen"));
        QCOMPARE(s.hotkeySlot(28), QStringLiteral("Soft Air"));

        QVERIFY(s.redo());
        QCOMPARE(s.hotkeySlot(27), QStringLiteral("Soft Air"));
        QCOMPARE(s.hotkeySlot(28), QStringLiteral("Ink Pen"));

        // Save/load roundtrip preserves hotkey slots and row labels
        QVERIFY(s.setRowLabel(3, QStringLiteral("Paint")));
        QVERIFY(s.save());

        BrushBrowserStore s2(path);
        QVERIFY(s2.load());
        QVERIFY(s2.hasLoadedHotkeysFromJson());
        QCOMPARE(s2.hotkeySlot(27), QStringLiteral("Soft Air"));
        QCOMPARE(s2.hotkeySlot(28), QStringLiteral("Ink Pen"));
        QCOMPARE(s2.rowLabel(3), QStringLiteral("Paint"));
    }

    void testDuplicateVirtualCopiesAreIndependent()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("dups.json"));

        BrushBrowserStore s(path);
        const QStringList added = s.addPresets({QStringLiteral("Ballpoint"), QStringLiteral("Ballpoint")},
                                               BrushBrowserStore::kRootId);
        QCOMPARE(added.size(), 2);
        const QString copyA = added[0];
        const QString copyB = added[1];

        // Assign hotkey slot 19 specifically to copyA
        QVERIFY(s.setHotkeySlot(19, QStringLiteral("Ballpoint"), copyA));
        QCOMPARE(s.hotkeySlotNodeId(19), copyA);
        QCOMPARE(s.slotsForEntry(QStringLiteral("Ballpoint"), copyA), QVector<int>({19}));
        QVERIFY(s.slotsForEntry(QStringLiteral("Ballpoint"), copyB).isEmpty());

        // Search by slot code matches ONLY copyA, not copyB
        const QStringList hits = s.searchNodes(QStringLiteral("2N2"));
        QCOMPARE(hits, QStringList({copyA}));

        // Rename copyA without affecting copyB
        QVERIFY(s.rename(copyA, QStringLiteral("Ballpoint Sketch")));
        QCOMPARE(s.displayLabel(copyA), QStringLiteral("Ballpoint Sketch"));
        QCOMPARE(s.displayLabel(copyB), QStringLiteral("Ballpoint"));

        // Pin icon on copyA without affecting copyB
        QVERIFY(s.setEntriesIcon({{copyA, QStringLiteral("Ballpoint")}}, QStringLiteral("star")));
        QCOMPARE(s.presetIcon(QStringLiteral("Ballpoint"), copyA), QStringLiteral("star"));
        QCOMPARE(s.presetIcon(QStringLiteral("Ballpoint"), copyB), QString());

        // Save/load roundtrip preserves exact per-copy binding
        QVERIFY(s.save());
        BrushBrowserStore s2(path);
        QVERIFY(s2.load());
        QCOMPARE(s2.hotkeySlotNodeId(19), copyA);
        QCOMPARE(s2.slotsForEntry(QStringLiteral("Ballpoint"), copyA), QVector<int>({19}));
        QVERIFY(s2.slotsForEntry(QStringLiteral("Ballpoint"), copyB).isEmpty());

        // Unassigning copyB does NOT remove copyA's hotkey; unassigning copyA does
        QVERIFY(!s2.unassignEntryHotkeys(QStringLiteral("Ballpoint"), copyB));
        QCOMPARE(s2.hotkeySlot(19), QStringLiteral("Ballpoint"));
        QVERIFY(s2.unassignEntryHotkeys(QStringLiteral("Ballpoint"), copyA));
        QVERIFY(s2.hotkeySlot(19).isEmpty());
    }

    void testLegacyImport()
    {
        BrushBrowserStore s;
        QStringList legacy;
        for (int i = 0; i < 63; ++i) {
            legacy.append(i == 0 ? QStringLiteral("Adjust Lum")
                                 : (i == 62 ? QStringLiteral("Last Brush") : QStringLiteral("None")));
        }
        QCOMPARE(s.importLegacyHotkeys(legacy), 2);
        QCOMPARE(s.hotkeySlot(0), QStringLiteral("Adjust Lum"));
        QCOMPARE(s.hotkeySlot(1), QString());
        QCOMPARE(s.hotkeySlot(62), QStringLiteral("Last Brush"));
    }

    void testRealUserJsonCompatibility()
    {
        const QString userJson = QStringLiteral("/home/user/.local/share/krita/gumdrops_brush_browser.json");
        if (!QFile::exists(userJson)) {
            QSKIP("No user gumdrops_brush_browser.json present");
        }
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString copyPath = dir.filePath(QStringLiteral("copy.json"));
        QVERIFY(QFile::copy(userJson, copyPath));

        BrushBrowserStore s(copyPath);
        QVERIFY(s.load());
        const int rootItems = s.folderItemCount(BrushBrowserStore::kRootId);
        const int refCount = s.referencedPresetNames(true).size();
        const int hkCount = s.assignedHotkeyCount();
        QVERIFY(rootItems > 0);
        QVERIFY(refCount > 0);

        // Save and reload without losing a single node, reference, or hotkey
        QVERIFY(s.save());
        BrushBrowserStore s2(copyPath);
        QVERIFY(s2.load());
        QCOMPARE(s2.folderItemCount(BrushBrowserStore::kRootId), rootItems);
        QCOMPARE(s2.referencedPresetNames(true).size(), refCount);
        QCOMPARE(s2.assignedHotkeyCount(), hkCount);
    }

    void testPresetDiffEngine()
    {
        const QString xmlA = QStringLiteral(
            "<Preset paintopid=\"paintbrush\">"
            "<param name=\"CompositeOp\">normal</param>"
            "<param name=\"OpacityValue\">1.00000</param>"
            "<param name=\"PressureScatter\">false</param>"
            "<param name=\"Scattering/axisX\">true</param>"
            "</Preset>");
        const QString xmlB = QStringLiteral(
            "<Preset paintopid=\"paintbrush\">"
            "<param name=\"CompositeOp\">multiply</param>"
            "<param name=\"OpacityValue\">1</param>"
            "<param name=\"PressureScatter\">false</param>"
            "<param name=\"Scattering/axisX\">false</param>"
            "</Preset>");

        const auto rows = PresetDiffEngine::diffPresetXml(xmlA, xmlB);
        int activeDiffs = 0;
        int inactiveDiffs = 0;
        for (const auto &r : rows) {
            if (r.status != PresetDiffRow::Same) {
                if (r.inactive) ++inactiveDiffs;
                else ++activeDiffs;
            }
        }
        QCOMPARE(activeDiffs, 1);   // CompositeOp normal vs multiply (OpacityValue 1.00000 == 1)
        QCOMPARE(inactiveDiffs, 1); // Scattering/axisX when PressureScatter is false in both

        const QString text = PresetDiffEngine::formatDiffText(QStringLiteral("A"), QStringLiteral("B"), rows, false);
        QVERIFY(text.contains(QStringLiteral("Blending Mode")));
        QVERIFY(!text.contains(QStringLiteral("Scattering/axisX")));
    }
};

QTEST_MAIN(TestBrushBrowser)
#include "TestBrushBrowser.moc"
