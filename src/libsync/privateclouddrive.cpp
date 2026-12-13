/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "privateclouddrive.h"
#include "account.h"
#include "common/utility.h"
#include "config.h"
#include "configfile.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QScopeGuard>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUrl>
#include <atomic>

#ifdef Q_OS_WIN
#include <shlobj.h>
#include <windows.h>
#endif

namespace OCC::PrivateCloudDrive
{
namespace
{
constexpr auto firstLetter = PRIVATECLOUD_DRIVE_LETTER[0];
std::atomic<char> selectedLetter{firstLetter};

QString message(const char *text)
{
    return QCoreApplication::translate("PrivateCloudDrive", text);
}

bool sameTarget(const QString &left, const QString &right)
{
    return left.compare(right, Qt::CaseInsensitive) == 0;
}

QString defaultBackingPath(const QString &accountIdentity)
{
    if (accountIdentity.isEmpty()) {
        return {};
    }
    QByteArray identity;
#ifdef APPLICATION_SERVER_URL
    identity = QByteArray(APPLICATION_SERVER_URL);
#endif
    identity += '\n' + accountIdentity.toUtf8();
    const auto hash = QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/privateCloud/Files/") + hash;
}

QString canonicalAccountIdentity(const QUrl &serverUrl, const QString &accountId)
{
    if (!serverUrl.isValid() || serverUrl.isRelative() || serverUrl.scheme() != QStringLiteral("https") || serverUrl.host().isEmpty()
        || serverUrl.authority(QUrl::FullyEncoded).contains(QLatin1Char('@')) || serverUrl.hasQuery() || serverUrl.hasFragment()
        || !Account::isServerUrlAllowed(serverUrl) || accountId.trimmed().isEmpty() || accountId.contains(QChar::Null) || accountId.contains(QLatin1Char('\n'))
        || accountId.contains(QLatin1Char('\r'))) {
        return {};
    }
    auto normalized = serverUrl.adjusted(QUrl::NormalizePathSegments | QUrl::StripTrailingSlash);
    if (normalized.path() == QStringLiteral("/")) {
        normalized.setPath({});
    }
    if (normalized.port() == 443) {
        normalized.setPort(-1);
    }
    normalized.setHost(normalized.host().toCaseFolded());
    return normalized.toString(QUrl::FullyEncoded) + QLatin1Char('\n') + accountId;
}

QVariantMap adoptedRootSettings()
{
    QSettings settings(ConfigFile().configFile(), QSettings::IniFormat);
    settings.beginGroup(QStringLiteral("PrivateCloudBackingRoot"));
    QVariantMap result;
    for (const auto &key : settings.allKeys()) {
        result.insert(key, settings.value(key));
    }
    if (settings.status() != QSettings::NoError) {
        result.insert(QStringLiteral("InvalidConfiguration"), true);
    }
    return result;
}

bool ownsMapping(const QStringList &mappings, const QString &target)
{
    return mappings.size() == 1 && sameTarget(mappings.front(), target);
}

QString conflictError()
{
    return message("Drive %1 changed while connecting. Retry to find an available letter.").arg(driveRoot());
}

#ifdef Q_OS_WIN
QString rejectRedirectingAncestors(const QString &path)
{
    auto current = QDir::cleanPath(path);
    while (true) {
        const auto native = QDir::toNativeSeparators(current).toStdWString();
        const Utility::Handle handle(CreateFileW(native.c_str(),
                                                 0,
                                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                 nullptr,
                                                 OPEN_EXISTING,
                                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                                 nullptr));
        FILE_ATTRIBUTE_TAG_INFO attributes = {};
        if (!handle || !GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes))) {
            return message("The privateCloud files folder could not be verified.");
        }
        // Cloud Files tags describe placeholders; name-surrogate tags redirect paths.
        if ((attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(attributes.ReparseTag)) {
            return message("The privateCloud files folder cannot use a symbolic link or redirected folder.");
        }
        if (QDir(current).isRoot()) {
            return {};
        }
        const auto parent = QFileInfo(current).dir().absolutePath();
        if (sameTarget(parent, current)) {
            return message("The privateCloud files folder could not be verified.");
        }
        current = parent;
    }
}

QString windowsError()
{
    const auto error = GetLastError();
    //: %1 is a numeric Windows system error code.
    return message("Windows could not update the privateCloud drive (error %1).").arg(error);
}

class WindowsBackend final : public Detail::Backend
{
public:
    explicit WindowsBackend(const QString &root = driveRoot())
        : _root(root)
    {
    }

    QString validatePath(const QString &path, bool mustExist, QString *target) override
    {
        const QFileInfo info(path);
        if (path.isEmpty() || !info.isAbsolute() || (mustExist && !info.isDir())) {
            return message("The privateCloud files folder must be an existing local folder.");
        }
        QFileInfo ancestor(QDir::cleanPath(info.absoluteFilePath()));
        while (!ancestor.exists()) {
            const auto parent = ancestor.dir().absolutePath();
            if (parent == ancestor.absoluteFilePath()) {
                return message("The privateCloud files folder is unavailable.");
            }
            ancestor.setFile(parent);
        }
        if (!ancestor.isDir()) {
            return message("The privateCloud files location is not a folder.");
        }
        const auto redirectError = rejectRedirectingAncestors(ancestor.absoluteFilePath());
        if (!redirectError.isEmpty()) {
            return redirectError;
        }
        const auto canonicalAncestor = ancestor.canonicalFilePath();
        const auto storageError = Utility::syncRootStorageError(canonicalAncestor);
        if (!storageError.isEmpty()) {
            return storageError;
        }
        if (Utility::localStorageType(canonicalAncestor) != Utility::LocalStorageType::Internal) {
            return message("The privateCloud files folder requires an internal NTFS drive.");
        }
        const QStorageInfo storage(canonicalAncestor);
        if (!storage.isValid() || !storage.isReady() || storage.fileSystemType().toUpper() != QByteArrayLiteral("NTFS")) {
            return message("The privateCloud files folder requires an internal NTFS drive.");
        }
        const auto relativePath = QDir(ancestor.absoluteFilePath()).relativeFilePath(info.absoluteFilePath());
        const auto canonicalPath = QDir::cleanPath(QDir(canonicalAncestor).filePath(relativePath));
        if (canonicalPath.size() < 4 || canonicalPath.at(1) != u':' || canonicalPath.at(2) != u'/' || QDir(canonicalPath).isRoot()) {
            return message("The privateCloud files folder must be below an internal drive root.");
        }
        *target = QStringLiteral("\\??\\") + QDir::toNativeSeparators(canonicalPath);
        return {};
    }

    QString emptyDirectoryError(const QString &path) override
    {
        auto current = path;
        while (true) {
            const auto native = QDir::toNativeSeparators(current).toStdWString();
            const auto attributes = GetFileAttributesW(native.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                return message("The privateCloud files folder could not be inspected.");
            }
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                return message("Choose a folder outside existing cloud folders and redirected locations.");
            }
            if (QDir(current).isRoot()) {
                break;
            }
            current = QFileInfo(current).dir().absolutePath();
        }
        const auto wildcard = QDir::toNativeSeparators(QDir(path).filePath(QStringLiteral("*"))).toStdWString();
        WIN32_FIND_DATAW data = {};
        const auto handle = FindFirstFileW(wildcard.c_str(), &data);
        if (handle == INVALID_HANDLE_VALUE) {
            return GetLastError() == ERROR_FILE_NOT_FOUND ? QString() : message("The privateCloud files folder could not be inspected.");
        }
        const auto close = qScopeGuard([handle] {
            FindClose(handle);
        });
        do {
            const auto name = QString::fromWCharArray(data.cFileName);
            if (name != QStringLiteral(".") && name != QStringLiteral("..")) {
                return message("Choose an empty folder for privateCloud. Existing files and folders will not be adopted during setup.");
            }
        } while (FindNextFileW(handle, &data));
        return GetLastError() == ERROR_NO_MORE_FILES ? QString() : message("The privateCloud files folder could not be inspected.");
    }

    QString mappings(QStringList *targets) override
    {
        targets->clear();
        constexpr DWORD maximumMappingCharacters = 32768;
        wchar_t buffer[maximumMappingCharacters] = {};
        const auto device = _root.first(2).toStdWString();
        if (!QueryDosDeviceW(device.c_str(), buffer, maximumMappingCharacters)) {
            return GetLastError() == ERROR_FILE_NOT_FOUND ? QString() : windowsError();
        }
        for (const auto *item = buffer; *item; item += wcslen(item) + 1) {
            targets->append(QString::fromWCharArray(item));
        }
        return {};
    }

    QString addMapping(const QString &target) override
    {
        return changeMapping(target, DDD_RAW_TARGET_PATH);
    }

    QString removeMapping(const QString &target) override
    {
        return changeMapping(target, DDD_RAW_TARGET_PATH | DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE);
    }

    bool isFixedDrive() override
    {
        const auto root = QDir::toNativeSeparators(_root).toStdWString();
        return GetDriveTypeW(root.c_str()) == DRIVE_FIXED;
    }

    QVariant label() override
    {
        QSettings settings(shellKey(QStringLiteral("DefaultLabel")), QSettings::NativeFormat);
        return settings.value(QStringLiteral("."));
    }

    QString setLabel(const QVariant &value) override
    {
        return setShellValue(shellKey(QStringLiteral("DefaultLabel")), value);
    }

    QString restoreLegacyLabel(const QVariant &value) override
    {
        const QString key =
            QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons\\%1\\DefaultLabel").arg(_root.first(1));
        const QSettings settings(key, QSettings::NativeFormat);
        return settings.value(QStringLiteral(".")).toString() == QStringLiteral("privateCloud") ? setShellValue(key, value) : QString();
    }

    QVariant icon() override
    {
        QSettings settings(shellKey(QStringLiteral("DefaultIcon")), QSettings::NativeFormat);
        return settings.value(QStringLiteral("."));
    }

    QString setIcon(const QVariant &value) override
    {
        return setShellValue(shellKey(QStringLiteral("DefaultIcon")), value);
    }

    QVariantMap savedState() override
    {
        QSettings settings(stateKey(), QSettings::NativeFormat);
        return settings.value(QStringLiteral("State")).toMap();
    }

    QString saveState(const QVariantMap &state) override
    {
        QSettings settings(stateKey(), QSettings::NativeFormat);
        if (state.isEmpty()) {
            settings.remove(QStringLiteral("State"));
        } else {
            settings.setValue(QStringLiteral("State"), state);
        }
        settings.sync();
        return settings.status() == QSettings::NoError ? QString() : message("The privateCloud drive settings could not be saved.");
    }

private:
    const QString _root;

    QString changeMapping(const QString &target, DWORD flags)
    {
        const auto device = _root.first(2).toStdWString();
        const auto nativeTarget = target.toStdWString();
        return DefineDosDeviceW(flags, device.c_str(), nativeTarget.c_str()) ? QString() : windowsError();
    }

    QString shellKey(const QString &property) const
    {
        // The alias belongs to this user. Never assign a machine-wide icon or rename the backing volume.
        return QStringLiteral("HKEY_CURRENT_USER\\Software\\Classes\\Applications\\Explorer.exe\\Drives\\%1\\%2").arg(_root.first(1), property);
    }

    QString setShellValue(const QString &key, const QVariant &value) const
    {
        QSettings settings(key, QSettings::NativeFormat);
        if (settings.value(QStringLiteral(".")) == value) {
            return {};
        }
        if (value.isValid()) {
            settings.setValue(QStringLiteral("."), value);
        } else {
            settings.remove(QStringLiteral("."));
        }
        settings.sync();
        const auto root = QDir::toNativeSeparators(_root).toStdWString();
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, root.c_str(), nullptr);
        return settings.status() == QSettings::NoError ? QString() : message("The privateCloud drive appearance could not be saved.");
    }

    QString stateKey() const
    {
        return QStringLiteral("HKEY_CURRENT_USER\\Software\\privateCloud\\DriveMappings\\") + _root.first(1);
    }
};

QString lockPath()
{
    const auto directory = QString(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/privateCloud"));
    QDir().mkpath(directory);
    return directory + QStringLiteral("/drive-selection.lock");
}
#endif
}

bool isEnabled()
{
#if defined(Q_OS_WIN) && defined(APPLICATION_SERVER_URL_ENFORCE) && defined(APPLICATION_SERVER_URL)
    return !QStringLiteral(APPLICATION_SERVER_URL).isEmpty();
#else
    return false;
#endif
}

QString driveRoot()
{
    return QLatin1Char(selectedLetter.load()) + QStringLiteral(":/");
}

QChar Detail::chooseLetter(QChar first, const QMap<QChar, DriveSlot> &slotsByLetter)
{
    QChar available;
    for (auto it = slotsByLetter.lowerBound(first); it != slotsByLetter.end() && it.key() <= u'Z'; ++it) {
        const auto &slot = it.value();
        if (!slot.savedTarget.isEmpty() && ownsMapping(slot.targets, slot.savedTarget)) {
            return it.key();
        }
        if (available.isNull() && slot.targets.isEmpty() && !slot.reserved) {
            available = it.key();
        }
    }
    return available;
}

static QString selectAvailableDrive(bool restoreUnusedLetters)
{
#ifdef Q_OS_WIN
    if (isEnabled()) {
        const auto logical = GetLogicalDrives();
        if (!logical) {
            return windowsError();
        }
        // Disconnected persistent network drives may lack a current DOS device.
        const auto remembered = QSettings(QStringLiteral("HKEY_CURRENT_USER\\Network"), QSettings::NativeFormat).childGroups();
        QMap<QChar, Detail::DriveSlot> slotsByLetter;
        // The opt-in integration tests have permission for their single test drive only.
        const auto lastLetter =
            QStandardPaths::isTestModeEnabled() && qEnvironmentVariable("PRIVATECLOUD_TEST_DRIVE_MAPPING") == QStringLiteral("1") ? firstLetter : 'Z';
        for (auto letter = firstLetter; letter <= lastLetter; ++letter) {
            const QChar key = QLatin1Char(letter);
            auto &slot = slotsByLetter[key];
            WindowsBackend backend(key + QStringLiteral(":/"));
            const auto error = backend.mappings(&slot.targets);
            if (!error.isEmpty()) {
                return error;
            }
            slot.reserved = (logical & (1UL << (letter - 'A'))) || remembered.contains(QString(key), Qt::CaseInsensitive);
            if (slot.targets.size() == 1 && slot.targets.first().startsWith(QStringLiteral("\\??\\"))) {
                slot.savedTarget = backend.savedState().value(QStringLiteral("target")).toString();
            }
        }
        const auto selected = Detail::chooseLetter(QLatin1Char(firstLetter), slotsByLetter);
        if (selected.isNull()) {
            return message("No drive letter is available from %1: through %2:. Free a letter and retry.")
                .arg(QLatin1Char(firstLetter))
                .arg(QLatin1Char(lastLetter));
        }
        if (restoreUnusedLetters) {
            // A logoff can drop our DOS device but leave per-user Explorer settings.
            // A different letter can now be free. Only touch previously managed letters.
            const QSettings mappings(QStringLiteral("HKEY_CURRENT_USER\\Software\\privateCloud\\DriveMappings"), QSettings::NativeFormat);
            for (const auto &name : mappings.childGroups()) {
                if (name.size() != 1 || name.front() == selected || !slotsByLetter.contains(name.front())) {
                    continue;
                }
                WindowsBackend previous(name + QStringLiteral(":/"));
                const auto cleanupError = Detail::restoreOrphanedAppearance(slotsByLetter.value(name.front()), previous);
                if (!cleanupError.isEmpty()) {
                    qWarning() << "Could not restore the previous drive appearance:" << name << cleanupError;
                }
            }
        }
        selectedLetter.store(selected.toLatin1());
    }
#else
    Q_UNUSED(restoreUnusedLetters)
#endif
    return {};
}

QString selectDrive()
{
    return selectAvailableDrive(false);
}

QString defaultSetupPath()
{
    return QStringLiteral("C:/PPCsyncConfig");
}

QString Detail::configureBackingPath(const QString &accountIdentity, const QString &path, Backend &backend, QSettings &settings, bool reuseVerifiedFolder)
{
    const auto separator = accountIdentity.indexOf(QLatin1Char('\n'));
    const auto identity = separator > 0 ? canonicalAccountIdentity(QUrl(accountIdentity.first(separator)), accountIdentity.mid(separator + 1)) : QString();
    if (identity.isEmpty()) {
        return message("The privateCloud account could not be verified. Sign in again before choosing a files folder.");
    }
    const auto normalizedPath = QDir::fromNativeSeparators(path);
    if (normalizedPath.startsWith(driveRoot(), Qt::CaseInsensitive)) {
        return message("Choose a local folder outside the privateCloud drive.");
    }
    const auto canonicalSeparator = identity.indexOf(QLatin1Char('\n'));
    auto record = QVariantMap{{QStringLiteral("ServerUrl"), identity.first(canonicalSeparator)},
                              {QStringLiteral("AccountId"), identity.mid(canonicalSeparator + 1)},
                              {QStringLiteral("Path"), normalizedPath}};
    QString error;
    const auto admittedPath = Detail::backingPath(identity, record, backend, &error);
    if (admittedPath.isEmpty()) {
        return error;
    }
    error = reuseVerifiedFolder ? QString() : backend.emptyDirectoryError(admittedPath);
    if (!error.isEmpty()) {
        return error;
    }
    record[QStringLiteral("Path")] = admittedPath;
    settings.sync();
    if (!settings.group().isEmpty() || settings.status() != QSettings::NoError || !settings.isWritable()) {
        return message("The privateCloud files folder settings could not be saved.");
    }
    settings.setAtomicSyncRequired(true);
    settings.beginGroup(QStringLiteral("PrivateCloudBackingRoot"));
    const auto endGroup = qScopeGuard([&settings] {
        settings.endGroup();
    });
    QVariantMap previous;
    for (const auto &key : settings.allKeys()) {
        previous.insert(key, settings.value(key));
    }
    const auto writeRecord = [&settings](const QVariantMap &values) {
        settings.remove(QString());
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            settings.setValue(it.key(), it.value());
        }
    };
    writeRecord(record);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        writeRecord(previous);
        settings.sync();
        return message("The privateCloud files folder settings could not be saved.");
    }
    return {};
}

QString configureBackingPath(const QString &accountIdentity, const QString &path, bool reuseVerifiedFolder)
{
#ifdef Q_OS_WIN
    if (isEnabled()) {
        WindowsBackend backend;
        QSettings settings(ConfigFile().configFile(), QSettings::IniFormat);
        return Detail::configureBackingPath(accountIdentity, path, backend, settings, reuseVerifiedFolder);
    }
#else
    Q_UNUSED(accountIdentity)
    Q_UNUSED(path)
    Q_UNUSED(reuseVerifiedFolder)
#endif
    return message("The privateCloud files folder requires Windows.");
}

QString Detail::backingPath(const QString &accountIdentity, const QVariantMap &adoptedRoot, Backend &backend, QString *error)
{
    if (error) {
        error->clear();
    }
    if (adoptedRoot.isEmpty()) {
        return defaultBackingPath(accountIdentity);
    }
    const auto fail = [error](const QString &reason) {
        if (error) {
            *error = reason;
        }
        return QString();
    };
    const auto requiredKeys = QStringList{QStringLiteral("AccountId"), QStringLiteral("Path"), QStringLiteral("ServerUrl")};
    if (adoptedRoot.keys() != requiredKeys) {
        return fail(message("The adopted privateCloud folder must specify one server, account and folder."));
    }
    for (const auto &value : adoptedRoot) {
        if (value.metaType() != QMetaType::fromType<QString>() || value.toString().isEmpty()) {
            return fail(message("The adopted privateCloud folder settings are invalid."));
        }
    }
    const auto separator = accountIdentity.indexOf(QLatin1Char('\n'));
    const auto requestedIdentity =
        separator > 0 ? canonicalAccountIdentity(QUrl(accountIdentity.first(separator)), accountIdentity.mid(separator + 1)) : QString();
    const auto storedIdentity =
        canonicalAccountIdentity(QUrl(adoptedRoot.value(QStringLiteral("ServerUrl")).toString()), adoptedRoot.value(QStringLiteral("AccountId")).toString());
    if (requestedIdentity.isEmpty() || storedIdentity.isEmpty() || requestedIdentity != storedIdentity) {
        return fail(message("The adopted privateCloud folder belongs to a different server or account."));
    }
    const auto configuredPath = QDir::fromNativeSeparators(adoptedRoot.value(QStringLiteral("Path")).toString());
    if (configuredPath.size() < 4 || !configuredPath.at(0).isLetter() || configuredPath.at(1) != QLatin1Char(':') || configuredPath.at(2) != QLatin1Char('/')
        || configuredPath.mid(2).contains(QLatin1Char(':')) || configuredPath.split(QLatin1Char('/')).contains(QStringLiteral(".."))) {
        return fail(message("The adopted privateCloud folder must be an absolute folder below an internal drive root."));
    }
    const auto path = QDir::cleanPath(configuredPath);
    if (path.size() < 4) {
        return fail(message("The adopted privateCloud folder must be below an internal drive root."));
    }
    QString target;
    const auto validationError = backend.validatePath(path, true, &target);
    if (!validationError.isEmpty()) {
        return fail(validationError);
    }
    const auto expectedTarget = QString(QStringLiteral("\\??\\") + QString(path).replace(QLatin1Char('/'), QLatin1Char('\\')));
    if (!sameTarget(target, expectedTarget)) {
        return fail(message("The adopted privateCloud folder resolves to a different location."));
    }
    return path;
}

QString backingPath(const QString &accountIdentity, QString *error)
{
    const auto adoptedRoot = adoptedRootSettings();
    if (adoptedRoot.isEmpty()) {
        if (error) {
            error->clear();
        }
        return defaultBackingPath(accountIdentity);
    }
#ifdef Q_OS_WIN
    WindowsBackend backend;
    return Detail::backingPath(accountIdentity, adoptedRoot, backend, error);
#else
    if (error) {
        *error = message("The adopted privateCloud folder requires Windows.");
    }
    return {};
#endif
}

QString adoptedBackingPathError(const QString &accountIdentity, const QString &path)
{
    if (adoptedRootSettings().isEmpty()) {
        return {};
    }
    QString error;
    const auto expectedPath = backingPath(accountIdentity, &error);
    if (!error.isEmpty()) {
        return error;
    }
    if (expectedPath.isEmpty() || !sameTarget(QDir::cleanPath(QDir::fromNativeSeparators(path)), expectedPath)) {
        return message("The configured sync folder does not match the adopted privateCloud folder.");
    }
    return {};
}

QString Detail::checkAvailability(const QString &path, Backend &backend)
{
    QString target;
    auto error = backend.validatePath(path, false, &target);
    if (!error.isEmpty()) {
        return error;
    }
    QStringList mappings;
    error = backend.mappings(&mappings);
    if (!error.isEmpty()) {
        return error;
    }
    return mappings.isEmpty() || (ownsMapping(mappings, target) && sameTarget(backend.savedState().value(QStringLiteral("target")).toString(), target))
        ? QString()
        : conflictError();
}

bool Detail::isMapped(const QString &path, Backend &backend)
{
    const auto normalized = QDir::cleanPath(QString(path).replace(QLatin1Char('\\'), QLatin1Char('/')));
    if (normalized.size() < 4 || !normalized.at(0).isLetter() || normalized.at(1) != QLatin1Char(':') || normalized.at(2) != QLatin1Char('/')) {
        return false;
    }
    const auto target = QString(QStringLiteral("\\??\\") + QString(normalized).replace(QLatin1Char('/'), QLatin1Char('\\')));
    QStringList mappings;
    return backend.mappings(&mappings).isEmpty() && ownsMapping(mappings, target);
}

QString Detail::mount(const QString &path, Backend &backend)
{
    QString target;
    auto error = backend.validatePath(path, true, &target);
    if (!error.isEmpty()) {
        return error;
    }
    QStringList mappings;
    error = backend.mappings(&mappings);
    if (!error.isEmpty()) {
        return error;
    }
    const auto previousState = backend.savedState();
    if (!mappings.isEmpty() && (!ownsMapping(mappings, target) || !sameTarget(previousState.value(QStringLiteral("target")).toString(), target))) {
        return conflictError();
    }
    if (mappings.isEmpty() && !previousState.isEmpty() && !sameTarget(previousState.value(QStringLiteral("target")).toString(), target)) {
        // Windows removes logon-specific aliases at sign-out, but their saved
        // label and ownership state can survive. Finish that cleanup first.
        const auto previousPath = previousState.value(QStringLiteral("path")).toString();
        if (previousPath.isEmpty()) {
            return message("A previous privateCloud drive must be disconnected before connecting this account.");
        }
        error = Detail::unmount(previousPath, backend);
        if (!error.isEmpty()) {
            return error;
        }
        if (!backend.savedState().isEmpty()) {
            return message("A previous privateCloud drive must be disconnected before connecting this account.");
        }
        error = backend.mappings(&mappings);
        if (!error.isEmpty() || !mappings.isEmpty()) {
            return error.isEmpty() ? conflictError() : error;
        }
    }
    const auto created = mappings.isEmpty();
    if (created) {
        error = backend.addMapping(target);
        if (!error.isEmpty()) {
            return error;
        }
        error = backend.mappings(&mappings);
        if (!error.isEmpty() || !ownsMapping(mappings, target)) {
            backend.removeMapping(target);
            return error.isEmpty() ? conflictError() : error;
        }
    }
    if (!backend.isFixedDrive()) {
        if (created) {
            backend.removeMapping(target);
        }
        return message("Windows could not present privateCloud as a fixed drive.");
    }
    auto state = backend.savedState();
    if (!state.isEmpty() && !sameTarget(state.value(QStringLiteral("target")).toString(), target)) {
        if (created) {
            backend.removeMapping(target);
        }
        return message("A previous privateCloud drive must be disconnected before connecting this account.");
    }
    const auto createdState = state.isEmpty();
    // Use the same transparent, multiresolution cloud embedded in privateCloud.exe.
    const QString resource = QDir::toNativeSeparators(QCoreApplication::applicationFilePath()) + QStringLiteral(",0");
    const auto previousResource = state.value(QStringLiteral("iconResource"));
    if (createdState) {
        state.insert(QStringLiteral("target"), target);
        state.insert(QStringLiteral("path"), QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
    } else if (!previousResource.isValid()) {
        // Before drive icons, the user label lived in a different registry branch.
        error = backend.restoreLegacyLabel(state.take(QStringLiteral("previousLabel")));
    }
    if (!previousResource.isValid()) {
        const auto previousLabel = backend.label();
        if (previousLabel.isValid()) {
            state.insert(QStringLiteral("previousLabel"), previousLabel);
        }
        const auto previousIcon = backend.icon();
        if (previousIcon.isValid()) {
            state.insert(QStringLiteral("previousIcon"), previousIcon);
        }
    }
    const bool applyIcon = !previousResource.isValid() || backend.icon() == previousResource;
    if (error.isEmpty() && applyIcon && previousResource.toString() != resource) {
        state.insert(QStringLiteral("iconResource"), resource);
        error = backend.saveState(state);
    }
    if (error.isEmpty()) {
        error = backend.mappings(&mappings);
        if (!error.isEmpty() || !ownsMapping(mappings, target)) {
            if (created) {
                backend.removeMapping(target);
            }
            if (createdState) {
                backend.saveState({});
            }
            return error.isEmpty() ? conflictError() : error;
        }
        // A reconnect must preserve any label the user chose while mounted.
        if (!previousResource.isValid()) {
            error = backend.setLabel(QStringLiteral("privateCloud"));
        }
        if (error.isEmpty() && applyIcon && backend.icon().toString() != resource) {
            error = backend.mappings(&mappings);
            if (error.isEmpty()) {
                error = ownsMapping(mappings, target) ? backend.setIcon(resource) : conflictError();
            }
        }
    }
    if (!error.isEmpty() && created) {
        if (createdState && backend.savedState().isEmpty()) {
            // State persistence failed. Only this call knows it just created the alias.
            backend.removeMapping(target);
        } else {
            Detail::unmount(path, backend);
        }
    }
    return error;
}

static QString restoreAppearance(const QVariantMap &state, Detail::Backend &backend)
{
    QString error;
    const auto resource = state.value(QStringLiteral("iconResource"));
    if (!resource.isValid()) {
        error = backend.restoreLegacyLabel(state.value(QStringLiteral("previousLabel")));
    } else if (backend.label().toString() == QStringLiteral("privateCloud")) {
        error = backend.setLabel(state.value(QStringLiteral("previousLabel")));
    }
    if (error.isEmpty() && resource.isValid() && backend.icon() == resource) {
        error = backend.setIcon(state.value(QStringLiteral("previousIcon")));
    }
    return error.isEmpty() ? backend.saveState({}) : error;
}

QString Detail::restoreOrphanedAppearance(const DriveSlot &slot, Backend &backend)
{
    if (slot.reserved || !slot.targets.isEmpty()) {
        return {};
    }
    const auto state = backend.savedState();
    if (state.value(QStringLiteral("target")).toString().isEmpty() || state.value(QStringLiteral("path")).toString().isEmpty()) {
        return {};
    }
    // Recheck immediately before changing the shell values. Never remove a device here.
    QStringList mappings;
    const auto error = backend.mappings(&mappings);
    if (!error.isEmpty() || !mappings.isEmpty()) {
        return error;
    }
    return restoreAppearance(state, backend);
}

QString Detail::unmount(const QString &path, Backend &backend)
{
    const auto state = backend.savedState();
    const auto savedTarget = state.value(QStringLiteral("target")).toString();
    const auto normalizedPath = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    QString target;
    QString error;
    // A disconnected disk must not prevent removing this application's own alias.
    if (!savedTarget.isEmpty() && sameTarget(state.value(QStringLiteral("path")).toString(), normalizedPath)) {
        target = savedTarget;
    } else {
        error = backend.validatePath(path, false, &target);
        if (!error.isEmpty()) {
            return error;
        }
    }
    QStringList mappings;
    error = backend.mappings(&mappings);
    if (!error.isEmpty() || (!mappings.isEmpty() && !ownsMapping(mappings, target))) {
        return error;
    }
    if (savedTarget.isEmpty() || !sameTarget(savedTarget, target)) {
        // A manually defined alias can point to the same path. Its owner is not privateCloud.
        return {};
    }
    if (!mappings.isEmpty()) {
        error = backend.removeMapping(mappings.front());
        if (!error.isEmpty()) {
            return error;
        }
        error = backend.mappings(&mappings);
        if (!error.isEmpty() || !mappings.isEmpty()) {
            return error.isEmpty() ? conflictError() : error;
        }
    }
    return restoreAppearance(state, backend);
}

QString checkAvailability(const QString &path)
{
#ifdef Q_OS_WIN
    if (isEnabled()) {
        const auto error = selectDrive();
        if (!error.isEmpty()) {
            return error;
        }
        WindowsBackend backend;
        return Detail::checkAvailability(path, backend);
    }
#else
    Q_UNUSED(path)
#endif
    return message("The privateCloud drive is unavailable in this build.");
}

QString mount(const QString &path)
{
#ifdef Q_OS_WIN
    if (isEnabled()) {
        QLockFile lock(lockPath());
        if (!lock.tryLock()) {
            return message("Another privateCloud process is updating the drive. Try again.");
        }
        const auto error = selectAvailableDrive(true);
        if (!error.isEmpty()) {
            return error;
        }
        WindowsBackend backend;
        return Detail::mount(path, backend);
    }
#else
    Q_UNUSED(path)
#endif
    return message("The privateCloud drive is unavailable in this build.");
}

bool isMapped(const QString &path)
{
#ifdef Q_OS_WIN
    if (isEnabled()) {
        WindowsBackend backend;
        return Detail::isMapped(path, backend);
    }
#else
    Q_UNUSED(path)
#endif
    return false;
}

QString unmountChecked(const QString &path)
{
#ifdef Q_OS_WIN
    if (isEnabled() && !path.isEmpty()) {
        QLockFile lock(lockPath());
        if (!lock.tryLock()) {
            return message("Another privateCloud process is updating the drive. Try again.");
        }
        WindowsBackend backend;
        return Detail::unmount(path, backend);
    }
#else
    Q_UNUSED(path)
#endif
    return {};
}

void unmount(const QString &path)
{
    const auto error = unmountChecked(path);
    if (!error.isEmpty()) {
        qWarning() << error;
    }
}
}
