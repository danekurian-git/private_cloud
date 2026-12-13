// SPDX-License-Identifier: GPL-2.0-or-later
#include "privatecloudhistory.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <algorithm>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#include <dpapi.h>
#endif

namespace OCC
{
namespace
{
constexpr int maxEvents = 200;
constexpr int maxTitle = 384;
constexpr int maxDetails = 4096;
constexpr int maxBytes = 4 * 1024 * 1024;
constexpr int saveDelayMs = 3000;

#ifdef Q_OS_WIN
// Scope saved events to the signed-in Windows user and this privateCloud account.
QByteArray protect(QByteArray bytes, QByteArray key, bool encrypt)
{
    DATA_BLOB input{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE *>(bytes.data())};
    DATA_BLOB entropy{static_cast<DWORD>(key.size()), reinterpret_cast<BYTE *>(key.data())};
    DATA_BLOB output{};
    const auto ok = encrypt ? CryptProtectData(&input, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
                            : CryptUnprotectData(&input, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok) {
        return {};
    }
    const QByteArray result(reinterpret_cast<const char *>(output.pbData), output.cbData);
    LocalFree(output.pbData);
    return result;
}
#endif

QString requestLabel(const QByteArray &requestId)
{
    static const QRegularExpression safeId(QStringLiteral(R"(^[a-zA-Z0-9._:-]{1,128}$)"));
    const QString id = QString::fromLatin1(requestId.left(129));
    return safeId.match(id).hasMatch() ? QStringLiteral("Request ID: ") + id : QString{};
}
}

PrivateCloudHistory::PrivateCloudHistory(QObject *parent)
    : QObject(parent)
{
    _saveTimer.setSingleShot(true);
    _saveTimer.setInterval(saveDelayMs);
    connect(&_saveTimer, &QTimer::timeout, this, &PrivateCloudHistory::flush);
}

PrivateCloudHistory::~PrivateCloudHistory()
{
    flush();
}

QString PrivateCloudHistory::sanitized(QString text)
{
    // Only accept display strings and selected error fields. Never collect HTTP
    // bodies, headers, share targets, or the general debug stream.
    static const QRegularExpression controls(QStringLiteral(R"([\x00-\x08\x0b-\x1f\x7f\x{202a}-\x{202e}\x{2066}-\x{2069}])"));
    static const QRegularExpression secrets(QStringLiteral(
        R"rx((?i)\b(?:(?:proxy-)?authorization|(?:set-)?cookie|(?:app[-_ ]?)?password|passwd|(?:access[-_ ]?|refresh[-_ ]?|auth[-_ ]?)?token|api[-_ ]?key|secret|signature|session(?:id)?|nonce)["']?\s*[:=]\s*[^\n]*|\b(?:basic|bearer)\s+[a-z0-9+/=._-]+)rx"));
    static const QRegularExpression links(
        QStringLiteral(R"rx((?i)\b(?:https?|wss?|nc|file)://[^\s<>"']+|(?:^|\s)/(?:index\.php/)?s/[^ \n]+|\?[^\s]*=[^\s]*)rx"));
    text.truncate(maxDetails * 2);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    text.remove(controls);
    text.replace(secrets, QStringLiteral("[redacted]"));
    text.replace(links, QStringLiteral("[link removed]"));
    if (text.size() > maxDetails) {
        text.truncate(maxDetails - 1);
        text += QChar(0x2026);
    }
    return text.trimmed();
}

void PrivateCloudHistory::add(Kind kind, const QString &title, const QString &details, qint64 notificationId, const QDateTime &time)
{
    const auto when = time.isValid() ? time.toUTC() : QDateTime::currentDateTimeUtc();
    QString subject = sanitized(title).simplified().left(maxTitle);
    const auto message = sanitized(details);
    if (subject.isEmpty() && message.isEmpty()) {
        return;
    }
    if (subject.isEmpty()) {
        subject = kind == Kind::Error ? tr("Sync error") : tr("Server notification");
    }
    if (notificationId > 0 && kind == Kind::Notification) {
        const auto it = std::find_if(_entries.cbegin(), _entries.cend(), [notificationId](const Entry &entry) {
            return entry.kind == Kind::Notification && entry.notificationId == notificationId;
        });
        if (it != _entries.cend()) {
            if (it->title == subject && it->details == message) {
                return;
            }
            _entries.erase(it);
        }
    }
    if (!_entries.isEmpty() && _entries.constFirst().kind == kind && _entries.constFirst().title == subject && _entries.constFirst().details == message
        && _entries.constFirst().notificationId == notificationId && qAbs(_entries.constFirst().time.secsTo(when)) <= 60) {
        auto &latest = _entries.first();
        latest.time = when;
        latest.count = qMin(latest.count, 999999) + 1;
    } else {
        if (_entries.size() >= maxEvents) {
            _entries.removeLast();
        }
        _entries.prepend(Entry{_nextSerial++, when, kind, subject, message, 1, notificationId});
    }
    if (!_file.isEmpty() && !_saveTimer.isActive()) {
        _dirty = true;
        _saveTimer.start();
    }
    Q_EMIT changed();
}

QString PrivateCloudHistory::categoryText(ErrorCategory category)
{
    switch (category) {
    case ErrorCategory::NetworkError:
        return tr("Network error");
    case ErrorCategory::InsufficientRemoteStorage:
        return tr("Insufficient server storage");
    default:
        return tr("Sync error");
    }
}

void PrivateCloudHistory::addFileError(const SyncFileItem &item, ErrorCategory category)
{
    if (item._status == SyncFileItem::Success || item._status == SyncFileItem::NoStatus
        || (item._status == SyncFileItem::FileIgnored && !item._isUploadForbiddenItemKept)) {
        return;
    }
    const QString operation = item._direction == SyncFileItem::Up ? tr("Upload") : item._direction == SyncFileItem::Down ? tr("Download") : tr("Sync");
    const auto status = QMetaEnum::fromType<SyncFileItem::Status>().valueToKey(static_cast<int>(item._status));
    QStringList lines{item._file, item._errorString, operation + QStringLiteral(" / ") + QString::fromLatin1(status)};
    if (category != ErrorCategory::NoError) {
        lines.append(categoryText(category));
    }
    if (item._httpErrorCode) {
        lines.append(QStringLiteral("HTTP %1").arg(item._httpErrorCode));
    }
    lines << item._errorExceptionName << item._errorExceptionMessage << requestLabel(item._requestId);
    lines.removeAll(QString());
    lines.removeDuplicates();
    add(Kind::Error, item._errorString.isEmpty() ? tr("File issue") : item._errorString, lines.join(QLatin1Char('\n')));
}

void PrivateCloudHistory::addNetworkError(const QByteArray &job, const QByteArray &method, int status, int error, const QByteArray &requestId)
{
    const auto code = QMetaEnum::fromType<QNetworkReply::NetworkError>().valueToKey(error);
    QStringList lines{QString::fromLatin1(job), QString::fromLatin1(method)};
    if (status > 0) {
        lines << QStringLiteral("HTTP %1").arg(status);
    }
    lines << tr("Network error %1 (%2)").arg(error).arg(QString::fromLatin1(code)) << requestLabel(requestId);
    lines.removeAll(QString());
    add(Kind::Error, status > 0 ? tr("Server request failed (HTTP %1)").arg(status) : tr("Connection failed"), lines.join(QLatin1Char('\n')));
}

void PrivateCloudHistory::discard()
{
    _saveTimer.stop();
    _dirty = false;
    _entries.clear();
}

void PrivateCloudHistory::clear()
{
    discard();
    if (!_file.isEmpty() && QFile::exists(_file) && !QFile::remove(_file)) {
        _dirty = true;
        flush();
    }
    Q_EMIT changed();
}

void PrivateCloudHistory::forgetAccount()
{
    clear();
    _file.clear();
    _key.clear();
    Q_EMIT reset();
}

void PrivateCloudHistory::openAccount(const QString &directory, const QByteArray &identity)
{
    if (identity.isEmpty() || directory.isEmpty()) {
        forgetAccount();
        return;
    }
    const auto key = QCryptographicHash::hash(identity, QCryptographicHash::Sha256);
    const auto path = QDir(directory).filePath(QStringLiteral("events-%1.dat").arg(QString::fromLatin1(key.toHex())));
    if (_key == key && _file == path) {
        return;
    }
    flush();
    discard();
    Q_EMIT reset();
    _key = key;
    _file = path;
    load();
    Q_EMIT changed();
}

void PrivateCloudHistory::flush()
{
    _saveTimer.stop();
#ifdef Q_OS_WIN
    if (!_dirty || _file.isEmpty()) {
        return;
    }
    QJsonArray data;
    for (const auto &entry : std::as_const(_entries)) {
        data.append(QJsonObject{{QStringLiteral("time"), entry.time.toMSecsSinceEpoch()},
                                {QStringLiteral("error"), entry.kind == Kind::Error},
                                {QStringLiteral("title"), entry.title},
                                {QStringLiteral("details"), entry.details},
                                {QStringLiteral("count"), entry.count},
                                {QStringLiteral("id"), entry.notificationId}});
    }
    const auto sealed = protect(QJsonDocument(data).toJson(QJsonDocument::Compact), _key, true);
    QSaveFile out(_file);
    if (sealed.isEmpty() || sealed.size() > maxBytes || !QDir().mkpath(QFileInfo(_file).absolutePath()) || !out.open(QIODevice::WriteOnly)
        || out.write(sealed) != sealed.size() || !out.commit()) {
        qWarning("Could not save the protected privateCloud notification history.");
        return;
    }
    _dirty = false;
#endif
}

void PrivateCloudHistory::load()
{
#ifdef Q_OS_WIN
    QFile in(_file);
    if (!in.open(QIODevice::ReadOnly) || in.size() > maxBytes || in.size() <= 0) {
        return;
    }
    const auto data = QJsonDocument::fromJson(protect(in.read(maxBytes), _key, false)).array();
    for (const auto &value : data) {
        if (_entries.size() >= maxEvents) {
            break;
        }
        const auto row = value.toObject();
        if (!row.value(QStringLiteral("time")).isDouble() || !row.value(QStringLiteral("error")).isBool()) {
            continue;
        }
        _entries.append(Entry{_nextSerial++,
                              QDateTime::fromMSecsSinceEpoch(row.value(QStringLiteral("time")).toInteger(), Qt::UTC),
                              row.value(QStringLiteral("error")).toBool() ? Kind::Error : Kind::Notification,
                              sanitized(row.value(QStringLiteral("title")).toString()).left(maxTitle),
                              sanitized(row.value(QStringLiteral("details")).toString()),
                              qBound(1, row.value(QStringLiteral("count")).toInt(1), 1000000),
                              row.value(QStringLiteral("id")).toInteger()});
    }
#endif
}
}
