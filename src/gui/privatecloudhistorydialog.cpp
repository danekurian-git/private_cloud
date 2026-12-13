/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "privatecloudhistorydialog.h"
#include "privatecloudhistory.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace OCC
{
namespace
{
constexpr int initialWidth = 760;
constexpr int initialHeight = 540;
constexpr int refreshIntervalMs = 100;
enum Column {
    TimeColumn,
    TypeColumn,
    TitleColumn,
};
}

PrivateCloudHistoryDialog::PrivateCloudHistoryDialog(PrivateCloudHistory *history, QWidget *parent)
    : QDialog(parent)
    , _history(history)
{
    setWindowTitle(tr("Notifications and errors"));
    setObjectName(QStringLiteral("privateCloudHistoryDialog"));
    setModal(false);
    resize(initialWidth, initialHeight);
    auto *layout = new QVBoxLayout(this);
    auto *controls = new QHBoxLayout;
    _filter = new QComboBox(this);
    _filter->setAccessibleName(tr("Event type"));
    _filter->addItem(tr("All events"));
    _filter->addItem(tr("Notifications"), static_cast<int>(PrivateCloudHistory::Kind::Notification));
    _filter->addItem(tr("Errors"), static_cast<int>(PrivateCloudHistory::Kind::Error));
    controls->addWidget(_filter);
    _search = new QLineEdit(this);
    _search->setPlaceholderText(tr("Search titles and details"));
    _search->setAccessibleName(_search->placeholderText());
    _search->setClearButtonEnabled(true);
    controls->addWidget(_search, 1);
    layout->addLayout(controls);
    _summary = new QLabel(this);
    _summary->setTextFormat(Qt::PlainText);
    layout->addWidget(_summary);

    auto *panes = new QSplitter(Qt::Vertical, this);
    panes->setChildrenCollapsible(false);
    _events = new QTreeWidget(panes);
    _events->setAccessibleName(tr("Recent events"));
    _events->setHeaderLabels({tr("Local time"), tr("Type"), tr("Title")});
    _events->header()->setSectionResizeMode(TimeColumn, QHeaderView::ResizeToContents);
    _events->header()->setSectionResizeMode(TypeColumn, QHeaderView::ResizeToContents);
    _events->header()->setSectionsMovable(false);
    _events->setSelectionMode(QAbstractItemView::SingleSelection);
    _events->setRootIsDecorated(false);
    _events->setUniformRowHeights(true);
    _events->setAlternatingRowColors(true);
    _events->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _details = new QPlainTextEdit(panes);
    _details->setAccessibleName(tr("Event details"));
    _details->setReadOnly(true);
    _details->setTabChangesFocus(true);
    layout->addWidget(panes, 1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    _clear = buttons->addButton(tr("Clear history…"), QDialogButtonBox::ResetRole);
    _clear->setObjectName(QStringLiteral("privateCloudClearHistory"));
    _copy = buttons->addButton(tr("Copy details"), QDialogButtonBox::ActionRole);
    _copy->setObjectName(QStringLiteral("privateCloudCopyHistory"));
    _clear->setAutoDefault(false);
    _copy->setAutoDefault(false);
    layout->addWidget(buttons);

    _refreshTimer.setSingleShot(true);
    _refreshTimer.setInterval(refreshIntervalMs);
    connect(&_refreshTimer, &QTimer::timeout, this, &PrivateCloudHistoryDialog::refresh);
    connect(history, &PrivateCloudHistory::changed, this, [this] {
        if (isVisible() && !_refreshTimer.isActive()) {
            _refreshTimer.start();
        }
    });
    connect(history, &PrivateCloudHistory::reset, this, &PrivateCloudHistoryDialog::resetView);
    connect(history, &QObject::destroyed, this, &PrivateCloudHistoryDialog::resetView);
    connect(_filter, &QComboBox::currentIndexChanged, this, &PrivateCloudHistoryDialog::refresh);
    connect(_search, &QLineEdit::textChanged, this, &PrivateCloudHistoryDialog::refresh);
    connect(_events, &QTreeWidget::currentItemChanged, this, &PrivateCloudHistoryDialog::updateDetails);
    connect(_copy, &QPushButton::clicked, this, [this] {
        QApplication::clipboard()->setText(_details->toPlainText());
        _copy->setText(tr("Copied"));
    });
    connect(_clear, &QPushButton::clicked, this, &PrivateCloudHistoryDialog::confirmClear);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

void PrivateCloudHistoryDialog::showLatest()
{
    if (!_history) {
        return;
    }
    const QSignalBlocker blockFilter(_filter);
    const QSignalBlocker blockSearch(_search);
    _filter->setCurrentIndex(0);
    _search->setText({});
    _events->setCurrentItem(nullptr);
    refresh();
    if (isMinimized()) {
        showNormal();
    } else {
        show();
    }
    raise();
    activateWindow();
    _events->setFocus();
}

void PrivateCloudHistoryDialog::hideEvent(QHideEvent *event)
{
    _refreshTimer.stop();
    QDialog::hideEvent(event);
}

void PrivateCloudHistoryDialog::resetView()
{
    if (_confirmation) {
        _confirmation->reject();
    }
    hide();
    const QSignalBlocker blockFilter(_filter);
    const QSignalBlocker blockSearch(_search);
    _filter->setCurrentIndex(0);
    _search->setText({});
    _events->clear();
    _summary->clear();
    _details->clear();
    _copy->setEnabled(false);
    _clear->setEnabled(false);
}

void PrivateCloudHistoryDialog::refresh()
{
    _refreshTimer.stop();
    if (!_history) {
        return;
    }
    const auto *current = _events->currentItem();
    const auto selected = current ? current->data(TimeColumn, Qt::UserRole) : QVariant{};
    const auto filter = _filter->currentData();
    const auto search = _search->text().trimmed();
    const QSignalBlocker blockEvents(_events);
    _events->clear();
    QTreeWidgetItem *selection = nullptr;
    const auto &entries = _history->entries();
    for (const auto &entry : entries) {
        if (filter.isValid() && filter.toInt() != static_cast<int>(entry.kind)) {
            continue;
        }
        if (!search.isEmpty() && !entry.title.contains(search, Qt::CaseInsensitive) && !entry.details.contains(search, Qt::CaseInsensitive)) {
            continue;
        }
        auto *row = new QTreeWidgetItem(_events);
        row->setData(TimeColumn, Qt::UserRole, entry.serial);
        row->setText(TimeColumn, entry.time.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        row->setText(TypeColumn, entry.kind == PrivateCloudHistory::Kind::Error ? tr("Error") : tr("Notification"));
        //: %1 is the event title and %2 is the number of occurrences.
        row->setText(TitleColumn, entry.count > 1 ? tr("%1 (×%2)").arg(entry.title, QString::number(entry.count)) : entry.title);
        if (!selection || selected == row->data(TimeColumn, Qt::UserRole)) {
            selection = row;
        }
    }
    _events->setCurrentItem(selection);
    _clear->setEnabled(!entries.isEmpty());
    if (entries.isEmpty()) {
        _summary->setText(tr("No recent notifications or errors."));
    } else if (!selection) {
        _summary->setText(tr("No events match your filters."));
    } else {
        //: %1 is the number of visible events and %2 is the number stored locally.
        _summary->setText(tr("Showing %1 of %2, newest first").arg(_events->topLevelItemCount()).arg(entries.size()));
    }
    updateDetails();
}

void PrivateCloudHistoryDialog::updateDetails()
{
    const auto *row = _events->currentItem();
    QString text;
    if (_history && row) {
        const auto serial = row->data(TimeColumn, Qt::UserRole).toULongLong();
        const auto &entries = _history->entries();
        const auto it = std::find_if(entries.cbegin(), entries.cend(), [serial](const auto &entry) {
            return entry.serial == serial;
        });
        if (it != entries.cend()) {
            text = row->text(TimeColumn) + QStringLiteral("  ·  ") + row->text(TypeColumn) + u'\n' + row->text(TitleColumn);
            if (!it->details.isEmpty()) {
                text += QStringLiteral("\n\n") + it->details;
            }
        }
    }
    // Preserve a selection or scroll position when an unrelated event arrives.
    if (_details->toPlainText() != text) {
        _details->setPlainText(text);
        _copy->setText(tr("Copy details"));
    }
    _copy->setEnabled(!text.isEmpty());
}

void PrivateCloudHistoryDialog::confirmClear()
{
    if (!_history || _confirmation) {
        return;
    }
    _confirmation = new QMessageBox(QMessageBox::Question,
                                    tr("Clear history?"),
                                    tr("Clear all notifications and errors from this history? Your files and server notifications will stay unchanged."),
                                    QMessageBox::Yes | QMessageBox::Cancel,
                                    this);
    _confirmation->setAttribute(Qt::WA_DeleteOnClose);
    _confirmation->setDefaultButton(QMessageBox::Cancel);
    connect(_confirmation.data(), &QMessageBox::finished, this, [this](int result) {
        _confirmation.clear();
        if (result == QMessageBox::Yes && _history) {
            _history->clear();
            refresh();
        }
    });
    _confirmation->open();
}
}
