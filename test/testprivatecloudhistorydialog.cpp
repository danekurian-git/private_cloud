/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "privatecloudhistory.h"
#include "privatecloudhistorydialog.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QTreeWidget>
#include <QtTest>

using namespace OCC;

class TestPrivateCloudHistoryDialog : public QObject
{
    Q_OBJECT
    using Kind = PrivateCloudHistory::Kind;

private Q_SLOTS:
    void testFiltersAndCopyShowOnlySelectedEvent()
    {
        PrivateCloudHistory history;
        const auto localTime = QDateTime(QDate(2026, 12, 13), QTime(11, 25, 2));
        history.add(Kind::Notification, QStringLiteral("<b>Team update</b>"), QStringLiteral("First line\nSecond line"), 32, localTime);
        history.add(Kind::Error, QStringLiteral("Upload failed"), QStringLiteral("HTTP 503\nreport.pdf"));
        PrivateCloudHistoryDialog dialog(&history);
        dialog.showLatest();
        QVERIFY(!dialog.isModal());
        auto *rows = dialog.findChild<QTreeWidget *>();
        auto *details = dialog.findChild<QPlainTextEdit *>();
        auto *filter = dialog.findChild<QComboBox *>();
        auto *search = dialog.findChild<QLineEdit *>();
        auto *copy = dialog.findChild<QPushButton *>(QStringLiteral("privateCloudCopyHistory"));
        QVERIFY(rows && details && filter && search && copy);
        QCOMPARE(rows->topLevelItemCount(), 2);
        QCOMPARE(rows->currentItem(), rows->topLevelItem(0));
        QVERIFY(details->isReadOnly());
        QVERIFY(details->toPlainText().contains(QStringLiteral("HTTP 503\nreport.pdf")));
        filter->setCurrentText(QStringLiteral("Notifications"));
        QCOMPARE(rows->topLevelItemCount(), 1);
        const auto text = details->toPlainText();
        QVERIFY(text.contains(QStringLiteral("2026-12-13 11:25:02")));
        QVERIFY(text.contains(QStringLiteral("<b>Team update</b>")));
        QVERIFY(text.contains(QStringLiteral("First line\nSecond line")));
        QVERIFY(!text.contains(QStringLiteral("report.pdf")));
        const auto previous = QApplication::clipboard()->text();
        const auto restore = qScopeGuard([previous] {
            QApplication::clipboard()->setText(previous);
        });
        copy->click();
        QCOMPARE(QApplication::clipboard()->text(), text);
        search->setText(QStringLiteral("REPORT.PDF"));
        QCOMPARE(rows->topLevelItemCount(), 0);
        QVERIFY(details->toPlainText().isEmpty());
        QVERIFY(!copy->isEnabled());
        filter->setCurrentText(QStringLiteral("Errors"));
        QCOMPARE(rows->topLevelItemCount(), 1);
        QVERIFY(details->toPlainText().contains(QStringLiteral("report.pdf")));
        QVERIFY(copy->isEnabled());
        dialog.showLatest();
        QCOMPARE(filter->currentIndex(), 0);
        QVERIFY(search->text().isEmpty());
        QCOMPARE(rows->topLevelItemCount(), 2);
        QCOMPARE(rows->currentItem(), rows->topLevelItem(0));
    }

    void testBurstPreservesSelectionAndClosedViewIsIdle()
    {
        PrivateCloudHistory history;
        PrivateCloudHistoryDialog dialog(&history);
        dialog.showLatest();
        auto *rows = dialog.findChild<QTreeWidget *>();
        auto *details = dialog.findChild<QPlainTextEdit *>();
        QVERIFY(rows && details);
        QCOMPARE(rows->topLevelItemCount(), 0);
        history.add(Kind::Notification, QStringLiteral("First"), QStringLiteral("Selected body"), 1);
        history.add(Kind::Notification, QStringLiteral("Second"), {}, 2);
        QTRY_COMPARE(rows->topLevelItemCount(), 2);
        rows->setCurrentItem(rows->topLevelItem(1));
        const auto selected = details->toPlainText();
        QVERIFY(selected.contains(QStringLiteral("Selected body")));
        QSignalSpy resets(rows->model(), &QAbstractItemModel::modelReset);
        for (int i = 3; i <= 20; ++i) {
            history.add(Kind::Notification, QString::number(i), {}, i);
        }
        QCOMPARE(resets.count(), 0);
        QTRY_COMPARE(rows->topLevelItemCount(), 20);
        QCOMPARE(resets.count(), 1);
        QCOMPARE(details->toPlainText(), selected);
        QCOMPARE(rows->currentItem(), rows->topLevelItem(19));
        dialog.close();
        history.add(Kind::Error, QStringLiteral("Newest"), QStringLiteral("Connection refused"));
        // Allow the normal refresh interval to pass with the window closed.
        constexpr auto closedWaitMs = 200;
        QTest::qWait(closedWaitMs);
        QCOMPARE(rows->topLevelItemCount(), 20);
        QCOMPARE(resets.count(), 1);
        dialog.showLatest();
        QCOMPARE(rows->topLevelItemCount(), 21);
        QVERIFY(details->toPlainText().contains(QStringLiteral("Connection refused")));
    }

    void testClearRequiresConfirmation()
    {
        PrivateCloudHistory history;
        history.add(Kind::Error, QStringLiteral("Upload failed"), QStringLiteral("HTTP 503"));
        PrivateCloudHistoryDialog dialog(&history);
        dialog.showLatest();
        auto *clear = dialog.findChild<QPushButton *>(QStringLiteral("privateCloudClearHistory"));
        QVERIFY(clear && clear->isEnabled());
        clear->click();
        auto *box = dialog.findChild<QMessageBox *>();
        QVERIFY(box);
        QVERIFY(box->defaultButton() == box->button(QMessageBox::Cancel));
        box->button(QMessageBox::Cancel)->click();
        QCOMPARE(history.entries().size(), 1);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        clear->click();
        box = dialog.findChild<QMessageBox *>();
        QVERIFY(box);
        box->button(QMessageBox::Yes)->click();
        QVERIFY(history.entries().isEmpty());
        QCOMPARE(dialog.findChild<QTreeWidget *>()->topLevelItemCount(), 0);
        QVERIFY(dialog.findChild<QPlainTextEdit *>()->toPlainText().isEmpty());
        QVERIFY(!clear->isEnabled());
    }

    void testResetErasesVisibleDataAndClosesConfirmation()
    {
        PrivateCloudHistory history;
        history.add(Kind::Error, QStringLiteral("Confidential"), QStringLiteral("Old account"));
        PrivateCloudHistoryDialog dialog(&history);
        dialog.showLatest();
        auto *search = dialog.findChild<QLineEdit *>();
        search->setText(QStringLiteral("Old account"));
        history.add(Kind::Error, QStringLiteral("Pending update"), {});
        dialog.findChild<QPushButton *>(QStringLiteral("privateCloudClearHistory"))->click();
        QPointer<QMessageBox> confirmation = dialog.findChild<QMessageBox *>();
        QVERIFY(confirmation);
        Q_EMIT history.reset();
        QVERIFY(!dialog.isVisible());
        QVERIFY(!confirmation || !confirmation->isVisible());
        QVERIFY(search->text().isEmpty());
        QVERIFY(!search->isUndoAvailable());
        QCOMPARE(dialog.findChild<QTreeWidget *>()->topLevelItemCount(), 0);
        QVERIFY(dialog.findChild<QPlainTextEdit *>()->toPlainText().isEmpty());
        QVERIFY(!dialog.findChild<QPushButton *>(QStringLiteral("privateCloudCopyHistory"))->isEnabled());
    }
};

QTEST_MAIN(TestPrivateCloudHistoryDialog)
#include "testprivatecloudhistorydialog.moc"
