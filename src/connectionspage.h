#pragma once

#include <QStringList>
#include <QWidget>
#include <memory>

class QLabel;
class QLineEdit;
class QTableWidget;

namespace net {

class ConnectionsPage final : public QWidget {
public:
    explicit ConnectionsPage(QWidget *parent = nullptr);
    ~ConnectionsPage() override;
    void setAppFilter(const QString &app);

protected:
    void showEvent(QShowEvent *event) override;

private:
    void renderRows();
    void showProcessMenu(int row);
    class Capture;
    std::unique_ptr<Capture> m_capture;
    QLineEdit *m_filter;
    QLabel *m_status;
    QTableWidget *m_table;
    QStringList m_visibleKeys;
};

} // namespace net
