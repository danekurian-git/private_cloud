/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "account.h"
#include "activity/notificationhandler.h"
#include "testhelper.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>
#include <memory>

using namespace OCC;

class TestPrivateCloudNotifications : public QObject
{
    Q_OBJECT

    static QJsonDocument notification()
    {
        const QJsonArray data{QJsonObject{{QStringLiteral("notification_id"), 123},
                                          {QStringLiteral("subject"), QStringLiteral("New report")},
                                          {QStringLiteral("message"), QStringLiteral("Review by Friday.")}}};
        return QJsonDocument::fromJson(jsonValueToOccReply(data));
    }

    // Deliver the same two signals as JsonApiJob without creating a network job.
    static bool deliver(ServerNotificationHandler *handler, const QByteArray &etag, const QJsonDocument &document, int status)
    {
        if (!etag.isEmpty()
            && !QMetaObject::invokeMethod(handler, "slotEtagResponseHeaderReceived", Qt::DirectConnection, Q_ARG(QByteArray, etag), Q_ARG(int, status))) {
            return false;
        }
        return QMetaObject::invokeMethod(handler, "slotNotificationsReceived", Qt::DirectConnection, Q_ARG(QJsonDocument, document), Q_ARG(int, status));
    }

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
    }

    void testNotificationValidators_data()
    {
        QTest::addColumn<QByteArray>("previous");
        QTest::addColumn<QByteArray>("incoming");
        QTest::addColumn<int>("status");
        QTest::addColumn<bool>("accepted");
        QTest::newRow("no-etag") << QByteArray{} << QByteArray{} << 200 << true;
        QTest::newRow("etag-disappears") << QByteArray("old") << QByteArray{} << 200 << true;
        QTest::newRow("first-etag") << QByteArray{} << QByteArray("new") << 200 << true;
        QTest::newRow("changed-etag") << QByteArray("old") << QByteArray("new") << 200 << true;
        QTest::newRow("repeated-etag") << QByteArray("old") << QByteArray("old") << 200 << false;
        QTest::newRow("not-modified") << QByteArray("old") << QByteArray{} << 304 << false;
        QTest::newRow("failed-request") << QByteArray("old") << QByteArray("new") << 503 << false;
    }

    void testNotificationValidators()
    {
        QFETCH(QByteArray, previous);
        QFETCH(QByteArray, incoming);
        QFETCH(int, status);
        QFETCH(bool, accepted);
        FakeAccountState state(Account::create());
        state.setNotificationsEtagResponseHeader(previous);
        auto *handler = new ServerNotificationHandler(&state, this);
        QSignalSpy received(handler, &ServerNotificationHandler::newNotificationList);
        QSignalSpy finished(handler, &ServerNotificationHandler::jobFinished);
        QVERIFY(deliver(handler, incoming, notification(), status));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(received.count(), accepted ? 1 : 0);
        QCOMPARE(state.notificationsEtagResponseHeader(), accepted ? incoming : previous);
        if (accepted) {
            const auto items = received.first().first().value<ActivityList>();
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.first()._id, 123);
            QCOMPARE(items.first()._subject, QStringLiteral("New report"));
            QCOMPARE(items.first()._message, QStringLiteral("Review by Friday."));
        }
    }

    void testInvalidBodyDoesNotConsumeNewValidator()
    {
        FakeAccountState state(Account::create());
        state.setNotificationsEtagResponseHeader("old");
        auto *invalid = new ServerNotificationHandler(&state, this);
        QSignalSpy received(invalid, &ServerNotificationHandler::newNotificationList);
        QSignalSpy finished(invalid, &ServerNotificationHandler::jobFinished);
        QVERIFY(deliver(invalid, "new", {}, 200));
        QCOMPARE(finished.count(), 1);
        QVERIFY(received.isEmpty());
        QCOMPARE(state.notificationsEtagResponseHeader(), QByteArray("old"));
        auto *retry = new ServerNotificationHandler(&state, this);
        QSignalSpy retried(retry, &ServerNotificationHandler::newNotificationList);
        QVERIFY(deliver(retry, "new", notification(), 200));
        QCOMPARE(retried.count(), 1);
    }

    void testLateResponseCannotCrossSessions()
    {
        auto state = std::make_unique<FakeAccountState>(Account::create());
        auto *handler = new ServerNotificationHandler(state.get(), this);
        QSignalSpy notifications(handler, &ServerNotificationHandler::newNotificationList);
        QSignalSpy calls(handler, &ServerNotificationHandler::newIncomingCallsList);
        QSignalSpy finished(handler, &ServerNotificationHandler::jobFinished);
        state->setStateForTesting(AccountState::SignedOut);
        state->setStateForTesting(AccountState::Connected);
        QVERIFY(deliver(handler, "old-session", notification(), 200));
        QVERIFY(notifications.isEmpty());
        QVERIFY(calls.isEmpty());
        QCOMPARE(finished.count(), 1);
        QVERIFY(state->notificationsEtagResponseHeader().isEmpty());
        auto *removed = new ServerNotificationHandler(state.get(), this);
        QSignalSpy stale(removed, &ServerNotificationHandler::newNotificationList);
        QSignalSpy completed(removed, &ServerNotificationHandler::jobFinished);
        state.reset();
        QVERIFY(deliver(removed, "removed", notification(), 200));
        QCOMPARE(completed.count(), 1);
        QVERIFY(stale.isEmpty());
    }
};

QTEST_MAIN(TestPrivateCloudNotifications)
#include "testprivatecloudnotifications.moc"
