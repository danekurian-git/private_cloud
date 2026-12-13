// SPDX-License-Identifier: GPL-2.0-or-later
#include "privatecloudhistory.h"
#include <QDir>
#include <QFile>
#include <QNetworkReply>
#include <QTemporaryDir>
#include <QTest>

using namespace OCC;

class TestPrivateCloudHistory : public QObject
{
    Q_OBJECT
    using Kind = PrivateCloudHistory::Kind;

private Q_SLOTS:
    void notificationsAreBoundedAndDistinct()
    {
        PrivateCloudHistory history;
        const auto now = QDateTime::currentDateTimeUtc();
        history.add(Kind::Notification, QStringLiteral("One"), QStringLiteral("Message body"), 42, now);
        history.add(Kind::Notification, QStringLiteral("Two"), QStringLiteral("Second body"), 43, now);
        history.add(Kind::Notification, QStringLiteral("One"), QStringLiteral("Message body"), 42, now);
        QCOMPARE(history.entries().size(), 2);
        QCOMPARE(history.entries().last().time, now);
        QCOMPARE(history.entries().first().details, QStringLiteral("Second body"));
        history.add(Kind::Notification, QStringLiteral("One"), QStringLiteral("Changed body"), 42, now);
        QCOMPARE(history.entries().size(), 2);
        QCOMPARE(history.entries().first().details, QStringLiteral("Changed body"));
        for (int i = 100; i < 500; ++i) {
            history.add(Kind::Notification, QString::number(i), {}, i);
        }
        QCOMPARE(history.entries().size(), 200);
        QCOMPARE(history.entries().last().notificationId, 300);
        QCOMPARE(history.entries().first().notificationId, 499);
    }

    void errorDiagnosticsAndPrivacy()
    {
        PrivateCloudHistory history;
        SyncFileItem item;
        item._file = QStringLiteral("Team/quarterly.pdf");
        item._status = SyncFileItem::Success;
        history.addFileError(item, ErrorCategory::NoError);
        item._status = SyncFileItem::FileIgnored;
        item._errorString = QStringLiteral("Excluded by choice");
        history.addFileError(item, ErrorCategory::NoError);
        QVERIFY(history.entries().isEmpty());
        item._isUploadForbiddenItemKept = true;
        history.addFileError(item, ErrorCategory::GenericError);
        QCOMPARE(history.entries().size(), 1);
        item._status = SyncFileItem::NormalError;
        item._direction = SyncFileItem::Down;
        item._errorString = QStringLiteral("Access denied");
        item._httpErrorCode = 403;
        item._requestId = "request-123";
        item._errorExceptionName = QStringLiteral("Forbidden");
        item._errorExceptionMessage = QStringLiteral(
            "Not allowed\nAuthorization: Basic VERYSECRET\nhttps://user:secret@example.test/s/private\n"
            "Cookie: session=VERYSECRET\napp_password=VERYSECRET\n{\"token\":\"VERYSECRET\"}");
        history.addFileError(item, ErrorCategory::NetworkError);
        history.addFileError(item, ErrorCategory::NetworkError);
        QCOMPARE(history.entries().size(), 2);
        QCOMPARE(history.entries().first().count, 2);
        const auto details = history.entries().first().details;
        for (const auto &part : QStringList{QStringLiteral("Team/quarterly.pdf"),
                                            QStringLiteral("HTTP 403"),
                                            QStringLiteral("Forbidden"),
                                            QStringLiteral("Not allowed"),
                                            QStringLiteral("request-123"),
                                            QStringLiteral("Download")}) {
            QVERIFY2(details.contains(part), qPrintable(part));
        }
        QVERIFY(!details.contains(QStringLiteral("secret"), Qt::CaseInsensitive));
        QVERIFY(!details.contains(QStringLiteral("example.test")));
        history.addNetworkError("PropfindJob", "PROPFIND", 503, QNetworkReply::ServiceUnavailableError, "abc123");
        const auto network = history.entries().first().details;
        QVERIFY(network.contains(QStringLiteral("HTTP 503")));
        QVERIFY(network.contains(QStringLiteral("PROPFIND")));
        QVERIFY(network.contains(QStringLiteral("ServiceUnavailableError")));
        QVERIFY(network.contains(QStringLiteral("abc123")));
        history.addNetworkError("GetJob", "GET", 0, QNetworkReply::TimeoutError, "bad\nrequest");
        QVERIFY(history.entries().first().details.contains(QStringLiteral("TimeoutError")));
        QVERIFY(!history.entries().first().details.contains(QStringLiteral("bad")));
    }

    void limitsUntrustedText()
    {
        PrivateCloudHistory history;
        history.add(Kind::Notification, QString(15000, QLatin1Char('x')), QString(15000, QLatin1Char('y')));
        QVERIFY(history.entries().first().title.size() <= 384);
        QVERIFY(history.entries().first().details.size() <= 4096);
        history.clear();
        QVERIFY(history.entries().isEmpty());
    }

#ifdef Q_OS_WIN
    void savedEventsAreProtectedAndAccountScoped()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PrivateCloudHistory start;
        start.openAccount(dir.path(), "account-A");
        start.add(Kind::Notification, QStringLiteral("Internal notice"), QStringLiteral("Private body"), 127);
        start.flush();
        const auto files = QDir(dir.path()).entryList(QDir::Files);
        QCOMPARE(files.size(), 1);
        QFile storage(dir.filePath(files.first()));
        QVERIFY(storage.open(QIODevice::ReadOnly));
        const auto data = storage.readAll();
        storage.close();
        QVERIFY(!data.isEmpty());
        QVERIFY(!data.contains("Private body"));
        PrivateCloudHistory restart;
        restart.openAccount(dir.path(), "account-A");
        QCOMPARE(restart.entries().size(), 1);
        QCOMPARE(restart.entries().first().details, QStringLiteral("Private body"));
        restart.openAccount(dir.path(), "account-B");
        QVERIFY(restart.entries().isEmpty());
        restart.add(Kind::Error, QStringLiteral("Other user"), {});
        restart.forgetAccount();
        restart.openAccount(dir.path(), "account-A");
        QCOMPARE(restart.entries().size(), 1);
        restart.forgetAccount();
        QVERIFY(!storage.exists());
        QVERIFY(restart.entries().isEmpty());
        QVERIFY(storage.open(QIODevice::WriteOnly));
        storage.write("corrupt");
        storage.close();
        restart.openAccount(dir.path(), "account-A");
        QVERIFY(restart.entries().isEmpty());
    }
#endif
};

QTEST_GUILESS_MAIN(TestPrivateCloudHistory)
#include "testprivatecloudhistory.moc"
