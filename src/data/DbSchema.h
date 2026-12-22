#pragma once

#include <QSqlDatabase>
#include <QString>
#include <atomic>

namespace DBSchema {

// Returns the canonical database path (${AppDir}/data/dataAgc.db),
// and auto-relocates legacy ${AppDir}/dataAgc.db (plus -wal, -shm) if present.
QString defaultDatabasePath();
// 过期记录 CSV 归档目录：数据库目录下的 archive/
QString csvArchiveDirectory();

// Ensure all required tables and indices exist. Returns true on success.
bool ensureAllTables(QSqlDatabase &db);

// System configuration helper functions (system_config table)
QString getConfig(QSqlDatabase &db, const QString &key, const QString &defaultValue = QString());
int getConfigInt(QSqlDatabase &db, const QString &key, int defaultValue);
bool getConfigBool(QSqlDatabase &db, const QString &key, bool defaultValue);
bool setConfig(QSqlDatabase &db, const QString &key, const QString &value);

// ---- 按日汇总表 record_day_counts(day, carrier_id, wheel_id, result, n) ----
// 每天、每个载具、轮位、结果的记录数，由 record 上的插入/删除/更新触发器维护（result 为 NULL 时记为 -1）。
// 数据查询页的 COUNT 与统计页的按架号/轮位汇总在整天边界、无图片名关键字时直接读它：冷缓存下只读几十页，
// 而不是在机械盘上随机读几千个时间索引页。旧库升级时只建表和触发器，历史数据由维护线程按天回填，
// 回填完成（kDayCountsReadyKey = 1）之前读取方回退到对 record 的 COUNT。
inline constexpr const char *kDayCountsReadyKey = "db/dayCountsReady";
inline constexpr const char *kDayCountsProgressKey = "db/dayCountsBackfillDay";
bool dayCountsReady(QSqlDatabase &db);
struct DayCountsBackfill {
    bool ok = true;
    bool done = false;   // 已回填到最后一天（或此前已完成）
    int days = 0;        // 本次回填的天数
    QString error;
};
// 逐天回填：每天一个短写事务（先删该天的汇总行，再按 record 重算），天与天之间让出写锁；
// 中断后从上次的日期继续（重算同一天是幂等的）。stop 置位时在天之间停止
DayCountsBackfill backfillDayCounts(QSqlDatabase db, const std::atomic_bool *stop = nullptr, int pauseMs = 20);

}
