#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

// 报警处理记录 CSV：每次在报警统计页确认"已处理 / 误报"后追加到当前 Windows 用户桌面上的固定文件。
// UTF-8 带 BOM（Excel 直接打开不乱码）；文件不存在或为空时先写表头，之后只追加、不覆盖。
// 列：时间, CARRIER ID, 驱动轮1..8, 走行轮1..8, 操作, 处理人, 备注。每个轮位事件一行，在该轮位列打标记：
//   × 已处理（正常处理换轮）  ☆ 误报  ○ 未检出（人工换轮时发现、软件未检出）
// CSV 不能保存颜色，只用符号区分。
namespace AlertCsvLog {

enum class Mark { Handled, FalseAlarm, Missed };

QString fileName();
// 当前用户桌面下的 fileName()；取不到桌面目录时返回空串
QString defaultPath();
QStringList header();
QString markSymbol(Mark mark);
QString operationText(Mark mark);
// wheel 为轮位 1..16（1～8 走行轮、9～16 驱动轮），无效轮位时不打标记
QStringList makeRow(const QDateTime &time, int rack, int wheel, Mark mark,
                    const QString &operatorName, const QString &remark);
// 追加若干行。写入失败（如文件正被 Excel 打开而被锁定）返回 false 并给出中文原因，已有内容不受影响。
bool appendRows(const QString &path, const QList<QStringList> &rows, QString &error);

} // namespace AlertCsvLog
