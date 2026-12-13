// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "progressdispatcher.h"
#include <QDateTime>
#include <QObject>
#include <QTimer>

namespace OCC
{
class PrivateCloudHistory final : public QObject
{
    Q_OBJECT
public:
    explicit PrivateCloudHistory(QObject *parent = nullptr);
    ~PrivateCloudHistory() override;
    static constexpr int maxEvents = 200;

    enum class Kind {
        Notification,
        Error,
    };
    struct Entry {
        quint64 serial;
        QDateTime time;
        Kind kind;
        QString title;
        QString details;
        int count;
        qint64 notificationId;
    };

    [[nodiscard]] const QList<Entry> &entries() const
    {
        return _entries;
    }
    void openAccount(const QString &directory, const QByteArray &identity);
    void forgetAccount();
    void clear();
    void add(Kind kind, const QString &title, const QString &details, qint64 notificationId = 0, const QDateTime &time = {});
    void addFileError(const SyncFileItem &item, ErrorCategory category);
    void addNetworkError(const QByteArray &job, const QByteArray &method, int status, int error, const QByteArray &requestId);
    [[nodiscard]] static QString sanitized(QString text);
    [[nodiscard]] static QString categoryText(ErrorCategory category);
    void flush();

Q_SIGNALS:
    void changed();
    void reset();

private:
    void load();
    void discard();
    QList<Entry> _entries;
    quint64 _nextSerial = 1;
    QTimer _saveTimer;
    QByteArray _key;
    QString _file;
    bool _dirty = false;
};
}
