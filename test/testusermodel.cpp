/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "account.h"
#include "accountmanager.h"
#include "activitylistmodeltestutils.h"
#include "configfile.h"
#include "foldermantestutils.h"
#include "libsync/privateclouddrive.h"
#include "syncenginetestutils.h"
#include "systray.h"
#include "tray/usermodel.h"

#include <QApplication>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

using namespace OCC;
using namespace Qt::StringLiterals;

class TestUserModel : public QObject
{
    Q_OBJECT

    QTemporaryDir _configDir;
    FolderManTestHelper _folderManHelper;
    AccountState *_accountState = nullptr;

private Q_SLOTS:
    void initTestCase()
    {
        Q_INIT_RESOURCE(resources);
        Q_INIT_RESOURCE(theme);
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(_configDir.isValid());
        ConfigFile::setConfDir(_configDir.path());
        Systray::instance()->create();
        auto account = Account::create();
        QVERIFY(account->setUrl(Account::enforcedServerUrl().isEmpty() ? QUrl(u"https://cloud.example.com"_s) : Account::enforcedServerUrl()));
        account->setDavUser(u"alice"_s);
        account->setCapabilities({{u"activity"_s, QVariantMap{}}});
        const auto network = new FakeQNAM({});
        network->setOverride([network](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeErrorReply(operation, request, network, 404);
        });
        account->setCredentials(new FakeCredentials(network));
        _accountState = AccountManager::instance()->addAccount(account);
        QVERIFY(_accountState);
        Q_EMIT AccountManager::instance()->accountListInitialized();
        QCOMPARE(UserModel::instance()->rowCount(), 1);
    }

    void cleanupTestCase()
    {
        AccountManager::instance()->removeAccountState(_accountState);
        _accountState = nullptr;
    }

    void privateCloudCapturesChangedNotificationsOnce()
    {
        if (!PrivateCloudDrive::isEnabled()) {
            QSKIP("Requires the privateCloud Windows client.");
        }
        auto *user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        QSignalSpy received(_accountState, &AccountState::privateCloudNotification);
        Activity first;
        first._id = 51;
        first._subject = u"First"_s;
        first._message = u"Body one"_s;
        first._type = Activity::NotificationType;
        Activity second = first;
        second._id = 52;
        second._message = u"Body two"_s;
        Activity hidden = first;
        hidden._id = 53;
        hidden._shouldNotify = false;
        user->slotBuildNotificationDisplay({hidden, second, first});
        QCOMPARE(received.count(), 2);
        QCOMPARE(received.at(0).at(1).toString(), first._message);
        QCOMPARE(received.at(1).at(1).toString(), second._message);
        user->slotBuildNotificationDisplay({hidden, second, first});
        QCOMPARE(received.count(), 2);
        second._message = u"Body two revised"_s;
        user->slotBuildNotificationDisplay({second, first});
        QCOMPARE(received.count(), 3);
        QCOMPARE(received.at(2).at(1).toString(), second._message);
    }

    void ignoredFileItemDoesNotRaiseAccountAlert()
    {
        auto user = UserModel::instance()->findUserForAccount(_accountState);
        QVERIFY(user);
        const auto modelIndex = UserModel::instance()->index(0);
        QVERIFY(UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap().isEmpty());

        user->getActivityModel()->addSyncFileItemToActivityList(ActivityListModelTestUtils::exampleFileIgnoredActivity(u"alice"_s));
        QVERIFY(!user->getActivityModel()->activityList().isEmpty());
        QVERIFY(UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap().isEmpty());

        auto softErrorActivity = Activity{};
        softErrorActivity._id = 99;
        softErrorActivity._type = Activity::SyncFileItemType;
        softErrorActivity._syncFileItemStatus = SyncFileItem::SoftError;
        softErrorActivity._dateTime = QDateTime::currentDateTime();
        softErrorActivity._subject = u"Sample soft error"_s;
        softErrorActivity._accName = u"alice"_s;
        softErrorActivity._folder = u"thingy"_s;
        user->getActivityModel()->addSyncFileItemToActivityList(softErrorActivity);

        const auto alert = UserModel::instance()->data(modelIndex, UserModel::AccountAlertRole).toMap();
        QCOMPARE(alert.value(QStringLiteral("title")).toString(), QCoreApplication::translate("OCC::SyncStatusSummary", "Some files could not be synced!"));
    }
};

QTEST_MAIN(TestUserModel)
#include "testusermodel.moc"
