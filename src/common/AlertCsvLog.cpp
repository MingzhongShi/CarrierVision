#include "common/AlertCsvLog.h"
#include "common/LogExport.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>

namespace AlertCsvLog {

namespace {

constexpr int kWheelsPerType = 8;
constexpr int kFirstDriveColumn = 2;
constexpr int kFirstWalkColumn = kFirstDriveColumn + kWheelsPerType;
constexpr int kOperationColumn = kFirstWalkColumn + kWheelsPerType;

QByteArray encodeRow(const QStringList &row)
{
    QString text;
    for (int i = 0; i < row.size(); ++i) {
        if (i > 0) text += u',';
        text += LogExport::csvField(row.at(i));
    }
    text += QStringLiteral("\r\n");
    return text.toUtf8();
}

} // namespace

QString fileName()
{
    return QStringLiteral("CarrierVision_报警处理记录.csv");
}

QString defaultPath()
{
    const QString desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    return desktop.isEmpty() ? QString() : QDir(desktop).filePath(fileName());
}

QStringList header()
{
    QStringList columns{QStringLiteral("时间"), QStringLiteral("CARRIER ID")};
    for (int i = 1; i <= kWheelsPerType; ++i) columns << QStringLiteral("驱动轮%1").arg(i);
    for (int i = 1; i <= kWheelsPerType; ++i) columns << QStringLiteral("走行轮%1").arg(i);
    columns << QStringLiteral("操作") << QStringLiteral("处理人") << QStringLiteral("备注");
    return columns;
}

QString markSymbol(Mark mark)
{
    switch (mark) {
    case Mark::Handled: return QStringLiteral("×");
    case Mark::FalseAlarm: return QStringLiteral("☆");
    case Mark::Missed: return QStringLiteral("○");
    }
    return {};
}

QString operationText(Mark mark)
{
    switch (mark) {
    case Mark::Handled: return QStringLiteral("已处理");
    case Mark::FalseAlarm: return QStringLiteral("误报");
    case Mark::Missed: return QStringLiteral("未检出");
    }
    return {};
}

QStringList makeRow(const QDateTime &time, int rack, int wheel, Mark mark,
                    const QString &operatorName, const QString &remark)
{
    QStringList row(header().size());
    row[0] = time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    row[1] = QString::number(rack);
    if (wheel >= 1 && wheel <= kWheelsPerType)
        row[kFirstWalkColumn + wheel - 1] = markSymbol(mark);
    else if (wheel > kWheelsPerType && wheel <= 2 * kWheelsPerType)
        row[kFirstDriveColumn + wheel - kWheelsPerType - 1] = markSymbol(mark);
    row[kOperationColumn] = operationText(mark);
    row[kOperationColumn + 1] = operatorName;
    row[kOperationColumn + 2] = remark;
    return row;
}

bool appendRows(const QString &path, const QList<QStringList> &rows, QString &error)
{
    // 同一进程内的处置请求可能并发完成，串行追加避免行交错
    static QMutex mutex;
    QMutexLocker locker(&mutex);
    if (path.isEmpty()) {
        error = QStringLiteral("找不到当前用户的桌面目录");
        return false;
    }
    if (rows.isEmpty()) return true;
    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) {
        error = QStringLiteral("无法创建目录 %1").arg(QDir::toNativeSeparators(info.absolutePath()));
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
        error = QStringLiteral("无法写入 %1（文件可能正被 Excel 打开，请关闭后再处置）：%2")
                    .arg(QDir::toNativeSeparators(path), file.errorString());
        return false;
    }
    QByteArray data;
    // 以打开后的实际大小判断：只有新建或空文件才写 BOM 和表头
    if (file.size() == 0) data += QByteArray("\xEF\xBB\xBF") + encodeRow(header());
    for (const QStringList &row : rows) data += encodeRow(row);
    if (file.write(data) != data.size() || !file.flush()) {
        error = QStringLiteral("写入 %1 失败：%2").arg(QDir::toNativeSeparators(path), file.errorString());
        return false;
    }
    return true;
}

} // namespace AlertCsvLog
