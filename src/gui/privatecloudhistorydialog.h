/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include <QDialog>
#include <QPointer>
#include <QTimer>

class QComboBox;
class QLabel;
class QLineEdit;
class QMessageBox;
class QPlainTextEdit;
class QPushButton;
class QTreeWidget;

namespace OCC
{
class PrivateCloudHistory;

class PrivateCloudHistoryDialog : public QDialog
{
    Q_OBJECT
public:
    explicit PrivateCloudHistoryDialog(PrivateCloudHistory *history, QWidget *parent = nullptr);
    void showLatest();

protected:
    void hideEvent(QHideEvent *event) override;

private:
    void refresh();
    void updateDetails();
    void confirmClear();
    void resetView();

    QPointer<PrivateCloudHistory> _history;
    QPointer<QMessageBox> _confirmation;
    QTimer _refreshTimer;
    QComboBox *_filter;
    QLineEdit *_search;
    QTreeWidget *_events;
    QLabel *_summary;
    QPlainTextEdit *_details;
    QPushButton *_copy;
    QPushButton *_clear;
};
}
