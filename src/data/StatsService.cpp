#include "data/StatsService.h"

#include "common/AgcUtils.h"
#include "common/AppLogger.h"
#include "data/DatabaseGuard.h"
#include "data/DbSchema.h"

#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QMap>
#include <QSqlError>
#include <QSqlQuery>
#include <QTime>
#include <QVector>

#include <algorithm>
#include <numeric>

namespace {

bool usable(const QSqlDatabase &db)
{
    return db.isValid() && db.isOpen();
}

// 计数来源：时间条件是整天边界且按日汇总表已回填完成时读 record_day_counts（每行带条数 n），
// 否则读 record 明细（每行计 1）。两表的 carrier_id / wheel_id / result 列同名，其余条件原样复用；
// 汇总表把 NULL 结果记为 -1，与明细里“既不是 1 也不是 0”的处理一致。
struct CountSource {
    QString table = QStringLiteral("record");
    QString weight = QStringLiteral("1"); // SUM(CASE ... THEN weight ...) 的单行权重
    QString count = QStringLiteral("COUNT(*)");
    QStringList where;
    QVector<QPair<QString, QVariant>> binds;
    bool summary = false;

    void bind(QSqlQuery &q) const
    {
        for (const auto &b : binds) q.bindValue(b.first, b.second);
    }
};

CountSource countSource(const QSqlDatabase &db, const QString &start, const QString &end)
{
    CountSource source;
    QString startDay;
    QString endDay;
    QSqlDatabase handle = db;
    if (AgcUtils::wholeDayRange(start, end, startDay, endDay) && DBSchema::dayCountsReady(handle)) {
        source.table = QStringLiteral("record_day_counts");
        source.weight = QStringLiteral("n");
        source.count = QStringLiteral("SUM(n)");
        source.summary = true;
        if (!startDay.isEmpty()) {
            source.where << QStringLiteral("day >= :start");
            source.binds.append({QStringLiteral(":start"), startDay});
        }
        if (!endDay.isEmpty()) {
            source.where << QStringLiteral("day <= :end");
            source.binds.append({QStringLiteral(":end"), endDay});
        }
        return source;
    }
    const QDateTime from = AgcUtils::parseFlexibleDateTime(start, false);
    const QDateTime to = AgcUtils::parseFlexibleDateTime(end, true);
    if (from.isValid() || start.trimmed().isEmpty()) {
        if (from.isValid()) {
            source.where << QStringLiteral("createtime >= :start");
            source.binds.append({QStringLiteral(":start"), AgcUtils::formatDateTime(from)});
        }
    } else {
        source.where << QStringLiteral("createtime >= :start");
        source.binds.append({QStringLiteral(":start"), start});
    }
    if (to.isValid() || end.trimmed().isEmpty()) {
        if (to.isValid()) {
            source.where << QStringLiteral("createtime <= :end");
            source.binds.append({QStringLiteral(":end"), AgcUtils::formatDateTime(to)});
        }
    } else {
        source.where << QStringLiteral("createtime <= :end");
        source.binds.append({QStringLiteral(":end"), end});
    }
    return source;
}

} // namespace

namespace StatsService {

QVariantList wheelGroupRackStats(const QSqlDatabase &db, const QString &startDate, const QString &endDate,
                                 int wheelLow, int wheelHigh)
{
    QVariantList out;
    if (!usable(db)) return out;

    CountSource source = countSource(db, startDate, endDate);
    source.where << QStringLiteral("wheel_id BETWEEN :low AND :high");
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT carrier_id, SUM(CASE WHEN result = 1 THEN %1 ELSE 0 END), "
                             "SUM(CASE WHEN result = 0 THEN %1 ELSE 0 END) FROM %2 WHERE %3 GROUP BY carrier_id")
                  .arg(source.weight, source.table, source.where.join(QStringLiteral(" AND "))));
    source.bind(q);
    q.bindValue(":low", wheelLow);
    q.bindValue(":high", wheelHigh);
    if (!q.exec()) {
        LOG_ERROR("架号统计数据库查询失败: {}", q.lastError().text().toStdString());
        return out;
    }

    struct Stat { qint64 ok = 0; qint64 ng = 0; };
    QVector<Stat> stats(50);
    while (q.next()) {
        const int rack = q.value(0).toInt();
        if (rack < 1 || rack > 50) continue;
        stats[rack - 1].ok = q.value(1).toLongLong();
        stats[rack - 1].ng = q.value(2).toLongLong();
    }

    for (int i = 0; i < 50; ++i) {
        QVariantMap row;
        const qint64 total = stats[i].ok + stats[i].ng;
        row[QStringLiteral("carrierId")] = i + 1;
        row[QStringLiteral("rack")] = i + 1;
        row[QStringLiteral("ok")] = stats[i].ok;
        row[QStringLiteral("ng")] = stats[i].ng;
        row[QStringLiteral("loss")] = total > 0 ? stats[i].ng * 100.0 / total : 0.0;
        out.append(row);
    }
    return out;
}

QVariantList rackWheelMonitorStatus(const QSqlDatabase &db)
{
    QVariantList out;
    if (!usable(db)) return out;

    QSqlQuery query(db);
    query.prepare(QStringLiteral(
        "SELECT carrier_id, wheel_id, result, createtime FROM carrier_wheel_status "
        "WHERE carrier_id BETWEEN 1 AND 50 AND wheel_id BETWEEN 1 AND 16"));

    if (!query.exec()) {
        // 回退兼容无状态缓存表时的旧窗口函数查询
        query.prepare(QStringLiteral(
            "SELECT carrier_id, wheel_id, result, createtime FROM ("
            " SELECT carrier_id, wheel_id, result, createtime,"
            " ROW_NUMBER() OVER (PARTITION BY carrier_id, wheel_id"
            " ORDER BY createtime DESC, rowid DESC) AS position FROM record"
            ") WHERE position=1 AND wheel_id BETWEEN 1 AND 16"));
        if (!query.exec()) {
            LOG_ERROR("rackWheelMonitorStatus 数据库查询失败: {}", query.lastError().text().toStdString());
            return out;
        }
    }

    while (query.next()) {
        const int rack = query.value(0).toInt();
        const int wheel = query.value(1).toInt();
        if (rack < 1 || rack > 50) continue;

        QVariantMap item;
        item.insert(QStringLiteral("carrierId"), rack);
        item.insert(QStringLiteral("rack"), rack);
        item.insert(QStringLiteral("wheelId"), wheel);
        item.insert(QStringLiteral("wheel"), wheel);
        item.insert(QStringLiteral("result"), query.value(2).toInt());
        item.insert(QStringLiteral("time"), query.value(3).toString());
        out.append(item);
    }
    return out;
}

QVariantList rackDriveWheelDeviation(const QSqlDatabase &db)
{
    QVariantList out;
    if (!usable(db)) return out;

    // 状态缓存表保存每个架号、轮位最后一次记录的时间和图片名，再按载具轮号覆盖索引回查该条记录的偏差值（最多 400 次索引查找）
    QSqlQuery query(db);
    query.prepare(QStringLiteral(
        "SELECT s.carrier_id, s.wheel_id, s.result, s.createtime,"
        " (SELECT r.deviation FROM record r"
        "  WHERE r.carrier_id = s.carrier_id AND r.wheel_id = s.wheel_id"
        "    AND r.createtime = s.createtime AND r.imagename = s.imagename"
        "  ORDER BY r.rowid DESC LIMIT 1)"
        " FROM carrier_wheel_status s"
        " WHERE s.carrier_id BETWEEN 1 AND 50 AND s.wheel_id BETWEEN 9 AND 16"));
    if (!query.exec()) {
        query.prepare(QStringLiteral(
            "SELECT carrier_id, wheel_id, result, createtime, deviation FROM ("
            " SELECT carrier_id, wheel_id, result, createtime, deviation,"
            " ROW_NUMBER() OVER (PARTITION BY carrier_id, wheel_id"
            " ORDER BY createtime DESC, rowid DESC) AS position FROM record"
            " WHERE carrier_id BETWEEN 1 AND 50 AND wheel_id BETWEEN 9 AND 16"
            ") WHERE position=1"));
        if (!query.exec()) {
            LOG_ERROR("偏差矩阵数据库查询失败: {}", query.lastError().text().toStdString());
            return out;
        }
    }

    while (query.next()) {
        const int rack = query.value(0).toInt();
        const int wheel = query.value(1).toInt();
        if (rack < 1 || rack > 50 || wheel < 9 || wheel > 16) continue;

        QVariantMap item;
        item.insert(QStringLiteral("rack"), rack);
        item.insert(QStringLiteral("wheel"), wheel);
        item.insert(QStringLiteral("result"), query.value(2).toInt());
        item.insert(QStringLiteral("time"), query.value(3).toString());
        const QVariant deviation = query.value(4);
        item.insert(QStringLiteral("deviation"), deviation.isNull() ? QVariant() : QVariant(deviation.toDouble()));
        out.append(item);
    }
    return out;
}

QVariantList rackPhotoCounts(const QSqlDatabase &db)
{
    QVariantList out;
    if (!usable(db)) return out;

    QVector<int> counts(50, 0);
    QSqlQuery query(db);
    // 计数表由触发器维护（DbSchema）；表不存在时回退到直接统计
    query.prepare(QStringLiteral(
        "SELECT carrier_id, total FROM carrier_wheel_counts "
        "WHERE carrier_id BETWEEN 1 AND 50 AND wheel_id = 1"));
    bool counted = query.exec();
    if (!counted) {
        query.prepare(QStringLiteral(
            "SELECT carrier_id, COUNT(*) FROM record "
            "WHERE carrier_id BETWEEN 1 AND 50 "
            "AND wheel_id = 1 "
            "GROUP BY carrier_id"));
        counted = query.exec();
    }
    if (counted) {
        while (query.next()) {
            const int rack = query.value(0).toInt();
            if (rack >= 1 && rack <= 50) counts[rack - 1] = query.value(1).toInt();
        }
    } else {
        LOG_ERROR("rackPhotoCounts 数据库统计失败: {}", query.lastError().text().toStdString());
    }

    for (int rack = 1; rack <= 50; ++rack) {
        QVariantMap item;
        item.insert(QStringLiteral("carrierId"), rack);
        item.insert(QStringLiteral("rack"), rack);
        item.insert(QStringLiteral("count"), counts[rack - 1]);
        out.append(item);
    }
    return out;
}

QVariantMap homepageCurrentDetection(const QSqlDatabase &db, int preferredRack)
{
    QVariantMap overview;
    QVariantList driveWheels;
    QVariantList walkingWheels;
    overview.insert(QStringLiteral("carrierId"), 0);
    overview.insert(QStringLiteral("rack"), 0);
    overview.insert(QStringLiteral("drive"), driveWheels);
    overview.insert(QStringLiteral("walking"), walkingWheels);
    overview.insert(QStringLiteral("drivePassRate"), 0.0);
    overview.insert(QStringLiteral("walkingPassRate"), 0.0);
    overview.insert(QStringLiteral("ngCount"), 0);
    overview.insert(QStringLiteral("totalCount"), 0);
    overview.insert(QStringLiteral("ngRate"), 0.0);
    if (!usable(db)) return overview;

    int rackNumber = preferredRack >= 1 && preferredRack <= 50 ? preferredRack : 0;
    if (rackNumber == 0) {
        QSqlQuery latestRackQuery(db);
        // 先经时间索引取最新时间，再在同一秒内按 rowid 取最后写入的记录；
        // 子查询过滤列加一元 + 号，避免规划器改走载具索引后整表排序
        if (latestRackQuery.exec(QStringLiteral(
                "SELECT carrier_id FROM record WHERE createtime = ("
                " SELECT createtime FROM record"
                " WHERE +carrier_id BETWEEN 1 AND 50 AND +wheel_id BETWEEN 1 AND 16"
                " ORDER BY createtime DESC LIMIT 1)"
                " AND carrier_id BETWEEN 1 AND 50 AND wheel_id BETWEEN 1 AND 16"
                " ORDER BY rowid DESC LIMIT 1"))
            && latestRackQuery.next()) {
            rackNumber = latestRackQuery.value(0).toInt();
        }
    }
    if (rackNumber < 1 || rackNumber > 50) return overview;
    overview.insert(QStringLiteral("carrierId"), rackNumber);
    overview.insert(QStringLiteral("rack"), rackNumber);

    auto placeholder = [](int wheel) {
        QVariantMap item;
        item.insert(QStringLiteral("wheelId"), wheel);
        item.insert(QStringLiteral("wheel"), wheel);
        item.insert(QStringLiteral("result"), -1);
        item.insert(QStringLiteral("time"), QString());
        item.insert(QStringLiteral("passRate"), 0.0);
        return item;
    };
    for (int wheel = 1; wheel <= 8; ++wheel) walkingWheels.append(placeholder(wheel));
    for (int wheel = 9; wheel <= 16; ++wheel) driveWheels.append(placeholder(wheel));

    QSqlQuery latestQuery(db);
    latestQuery.prepare(QStringLiteral(
        "SELECT wheel_id, result, createtime FROM carrier_wheel_status "
        "WHERE carrier_id = :rack AND wheel_id BETWEEN 1 AND 16"));
    latestQuery.bindValue(QStringLiteral(":rack"), rackNumber);
    if (!latestQuery.exec()) {
        latestQuery.prepare(QStringLiteral(
            "SELECT r.wheel_id, r.result, r.createtime FROM record r "
            "INNER JOIN ("
            "  SELECT wheel_id AS wheel, MAX(createtime) AS latestTime "
            "  FROM record WHERE carrier_id = :rack AND wheel_id BETWEEN 1 AND 16 "
            "  GROUP BY wheel_id"
            ") latest ON r.wheel_id = latest.wheel "
            "AND r.createtime = latest.latestTime "
            "WHERE r.carrier_id = :rack AND r.wheel_id BETWEEN 1 AND 16"));
        latestQuery.bindValue(QStringLiteral(":rack"), rackNumber);
    }
    if (latestQuery.exec()) {
        while (latestQuery.next()) {
            const int wheel = latestQuery.value(0).toInt();
            QVariantMap item;
            item.insert(QStringLiteral("wheelId"), wheel);
            item.insert(QStringLiteral("wheel"), wheel);
            item.insert(QStringLiteral("result"), latestQuery.value(1).toInt());
            item.insert(QStringLiteral("time"), latestQuery.value(2).toString());

            if (wheel >= 1 && wheel <= 8) walkingWheels[wheel - 1] = item;
            else if (wheel >= 9 && wheel <= 16) driveWheels[wheel - 9] = item;
        }
    }

    QSqlQuery rateQuery(db);
    rateQuery.prepare(QStringLiteral(
        "SELECT wheel_id, result FROM record "
        "WHERE carrier_id = :rack "
        "AND createtime >= :todayStart "
        "AND wheel_id BETWEEN 1 AND 16"));
    rateQuery.bindValue(QStringLiteral(":rack"), rackNumber);
    rateQuery.bindValue(QStringLiteral(":todayStart"),
                        AgcUtils::formatDateTime(QDateTime(QDate::currentDate(), QTime(0, 0))));
    QHash<int, int> passedCounts;
    QHash<int, int> totalCounts;
    if (rateQuery.exec()) {
        while (rateQuery.next()) {
            const int wheel = rateQuery.value(0).toInt();
            ++totalCounts[wheel];
            if (rateQuery.value(1).toInt() == 1) ++passedCounts[wheel];
        }
    }

    int ngCount = 0;
    int totalCount = 0;
    QSqlQuery totalQuery(db);
    // 计数表由触发器维护（DbSchema），无需每批都对保留期内全部记录做 COUNT；表不存在时回退到直接统计
    totalQuery.prepare(QStringLiteral(
        "SELECT COALESCE(SUM(total), 0), COALESCE(SUM(ng), 0) FROM carrier_wheel_counts "
        "WHERE carrier_id = :rack AND wheel_id BETWEEN 1 AND 16"));
    totalQuery.bindValue(QStringLiteral(":rack"), rackNumber);
    bool counted = totalQuery.exec();
    if (!counted) {
        totalQuery.prepare(QStringLiteral(
            "SELECT COUNT(*), SUM(CASE WHEN result = 0 THEN 1 ELSE 0 END) FROM record "
            "WHERE carrier_id = :rack AND wheel_id BETWEEN 1 AND 16"));
        totalQuery.bindValue(QStringLiteral(":rack"), rackNumber);
        counted = totalQuery.exec();
    }
    if (counted && totalQuery.next()) {
        totalCount = totalQuery.value(0).toInt();
        ngCount = totalQuery.value(1).toInt();
    }

    auto applyPassRate = [&](QVariantList &wheels) {
        for (int i = 0; i < wheels.size(); ++i) {
            QVariantMap item = wheels.at(i).toMap();
            const int wheel = item.value(QStringLiteral("wheel")).toInt();
            item.insert(QStringLiteral("passRate"), totalCounts.value(wheel) > 0
                        ? passedCounts.value(wheel) * 100.0 / totalCounts.value(wheel) : 0.0);
            wheels[i] = item;
        }
    };
    applyPassRate(driveWheels);
    applyPassRate(walkingWheels);

    overview.insert(QStringLiteral("drive"), driveWheels);
    overview.insert(QStringLiteral("walking"), walkingWheels);
    overview.insert(QStringLiteral("ngCount"), ngCount);
    overview.insert(QStringLiteral("totalCount"), totalCount);
    overview.insert(QStringLiteral("ngRate"), totalCount > 0 ? ngCount * 100.0 / totalCount : 0.0);
    return overview;
}

QVariantList wheelRackResultStats(const QSqlDatabase &db, const QString &startDate, const QString &endDate,
                                  int wheelNumber, const QString &resultType)
{
    QVariantList out;
    if (wheelNumber < 1 || wheelNumber > 16 || !usable(db)) return out;

    QVector<int> counts(50, 0);
    const bool isOk = resultType.compare(QStringLiteral("OK"), Qt::CaseInsensitive) == 0;
    CountSource source = countSource(db, startDate, endDate);
    source.where << QStringLiteral("wheel_id = :wheel AND result = :result");
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT carrier_id, %1 FROM %2 WHERE %3 GROUP BY carrier_id")
                  .arg(source.count, source.table, source.where.join(QStringLiteral(" AND "))));
    source.bind(q);
    q.bindValue(QStringLiteral(":wheel"), wheelNumber);
    q.bindValue(QStringLiteral(":result"), isOk ? 1 : 0);

    if (q.exec()) {
        while (q.next()) {
            const int rack = q.value(0).toInt();
            if (rack >= 1 && rack <= 50) counts[rack - 1] = q.value(1).toInt();
        }
    } else {
        LOG_ERROR("wheelRackResultStats 数据库查询失败: {}", q.lastError().text().toStdString());
    }

    const int totalResultCount = std::accumulate(counts.cbegin(), counts.cend(), 0);
    for (int i = 0; i < 50; ++i) {
        QVariantMap row;
        row[QStringLiteral("carrierId")] = i + 1;
        row[QStringLiteral("rack")] = i + 1;
        row[QStringLiteral("count")] = counts[i];
        row[QStringLiteral("percent")] = totalResultCount > 0 ? counts[i] * 100.0 / totalResultCount : 0.0;
        out.append(row);
    }
    return out;
}

QVariantList rackWheelResultStats(const QSqlDatabase &db, const QString &startDate, const QString &endDate,
                                  int rackNumber, const QString &resultType, int wheelType)
{
    QVariantList out;
    if (rackNumber < 1 || rackNumber > 50 || !usable(db)) return out;

    const bool isOk = resultType.compare(QStringLiteral("OK"), Qt::CaseInsensitive) == 0;
    const int firstWheel = wheelType == 0 ? 9 : 1; // 0 驱动轮 9～16，1 走行轮 1～8

    QVector<int> slotCounts(8, 0);
    CountSource source = countSource(db, startDate, endDate);
    source.where << QStringLiteral("carrier_id = :rack AND result = :result AND wheel_id BETWEEN :low AND :high");
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT wheel_id, %1 FROM %2 WHERE %3 GROUP BY wheel_id")
                      .arg(source.count, source.table, source.where.join(QStringLiteral(" AND "))));
    source.bind(query);
    query.bindValue(QStringLiteral(":rack"), rackNumber);
    query.bindValue(QStringLiteral(":result"), isOk ? 1 : 0);
    query.bindValue(QStringLiteral(":low"), firstWheel);
    query.bindValue(QStringLiteral(":high"), firstWheel + 7);

    if (query.exec()) {
        while (query.next()) {
            const int slot = query.value(0).toInt() - firstWheel;
            if (slot >= 0 && slot < 8) slotCounts[slot] += query.value(1).toInt();
        }
    } else {
        LOG_ERROR("rackWheelResultStats 数据库查询失败: {}", query.lastError().text().toStdString());
    }

    for (int s = 0; s < 8; ++s) {
        QVariantMap row;
        row.insert(QStringLiteral("rack"), rackNumber);
        row.insert(QStringLiteral("wheel"), firstWheel + s);
        row.insert(QStringLiteral("slot"), s + 1);
        row.insert(QStringLiteral("count"), slotCounts[s]);
        row.insert(QStringLiteral("result"), isOk ? QStringLiteral("OK") : QStringLiteral("NG"));
        out.append(row);
    }
    return out;
}

QVariantList gearSum(const QSqlDatabase &db, const QString &startDate, const QString &endDate,
                     const QString &rackno, const QVariantList &selectedTurns)
{
    const QString rackTrimmed = rackno.trimmed();
    bool rackOk = false;
    const int rackValue = rackTrimmed.toInt(&rackOk);
    const bool filterByRack = !rackTrimmed.isEmpty() && (!rackOk || rackValue > 0);

    // prepare wheel filter
    QStringList wheelList;
    {
        for (const QVariant &v : selectedTurns) {
            const int wheel = v.toInt();
            if (wheel >= 1 && wheel <= 16) wheelList << QString::number(wheel);
        }
    }

    // default counts map
    QMap<int,QPair<int,int>> counts; // wheel -> (ok,ng)
    int outputRangeStart = 1;
    int outputRangeEnd = 8;
    // If user provided an explicit contiguous eight-wheel list, adapt the output range.
    if (!wheelList.isEmpty()) {
        QList<int> wheels;
        for (const QString &s : wheelList) wheels.append(s.toInt());
        std::sort(wheels.begin(), wheels.end());
        int minw = wheels.first();
        int maxw = wheels.last();
        if (wheels.size() == 8 && maxw - minw == 7) {
            outputRangeStart = minw;
            outputRangeEnd = maxw;
        }
    }
    for (int i=outputRangeStart;i<=outputRangeEnd;i++) counts[i] = qMakePair(0,0);

    if (db.isValid() && db.isOpen()) {
        QSqlQuery q(db);
        CountSource source = countSource(db, startDate, endDate);
        source.where << QStringLiteral("wheel_id BETWEEN 1 AND 16");
        if (filterByRack) source.where << QStringLiteral("carrier_id = :rack");
        if (!wheelList.isEmpty()) source.where << QStringLiteral("wheel_id IN (%1)").arg(wheelList.join(","));
        const QString sql = QStringLiteral("SELECT wheel_id, result, %1 AS c FROM %2 WHERE %3 GROUP BY wheel_id, result")
                                .arg(source.count, source.table, source.where.join(QStringLiteral(" AND ")));

        if (!q.prepare(sql)) {
            LOG_ERROR("gearSum SQL 预处理失败: {}", q.lastError().text().toStdString());
        } else {
            source.bind(q);
            if (filterByRack) q.bindValue(":rack", rackValue);

            // Log final SQL and parameters for debugging
            LOG_DEBUG("gearSum SQL: {}", sql.toStdString());
            QStringList paramLog;
            for (const auto &b : std::as_const(source.binds))
                paramLog << QStringLiteral("%1=%2").arg(b.first, b.second.toString());
            if (filterByRack) paramLog << QStringLiteral(":rack=%1").arg(rackValue);
            else paramLog << QStringLiteral(":rack=ALL");
            if (!wheelList.isEmpty()) paramLog << QStringLiteral("wheels=%1").arg(wheelList.join(","));
            LOG_DEBUG("gearSum 参数: {}", paramLog.join(" ").toStdString());

            if (q.exec()) {
                while (q.next()) {
                    int wheel = q.value(0).toInt();
                    int res = q.value(1).toInt();
                    int c = q.value(2).toInt();
                    LOG_DEBUG("gearSum 行数据: wheel={} res={} count={}", wheel, res, c);
                    if (wheel >= outputRangeStart && wheel <= outputRangeEnd) {
                        if (res == 1) counts[wheel].first += c; else counts[wheel].second += c;
                    }
                }
            } else {
                LOG_ERROR("gearSum 数据库查询失败: {}", q.lastError().text().toStdString());
            }
        }
    } else {
        LOG_ERROR("gearSum 无法执行查询，数据库未连接");
    }

    QVariantList out;
    for (int i = outputRangeStart; i <= outputRangeEnd; ++i) {
        QVariantMap mapItem;
        mapItem.insert(QStringLiteral("wheel"), i);
        mapItem.insert(QStringLiteral("ok"), counts[i].first);
        mapItem.insert(QStringLiteral("ng"), counts[i].second);
        out.append(mapItem);
    }
    return out;
}

QVariant run(const QSqlDatabase &db, const QString &kind, const QVariantList &args, bool *ok)
{
    auto arg = [&](int i) { return args.value(i); };
    auto need = [&](int count) { return args.size() >= count; };
    bool known = true;
    QVariant result;

    if (kind == QLatin1String("driveWheelRackStats") && need(2)) {
        result = wheelGroupRackStats(db, arg(0).toString(), arg(1).toString(), 9, 16);
    } else if (kind == QLatin1String("walkingWheelRackStats") && need(2)) {
        result = wheelGroupRackStats(db, arg(0).toString(), arg(1).toString(), 1, 8);
    } else if (kind == QLatin1String("rackWheelMonitorStatus")) {
        result = rackWheelMonitorStatus(db);
    } else if (kind == QLatin1String("databaseInfo")) {
        QSqlDatabase handle = db;
        result = DatabaseGuard::databaseInfo(handle, DBSchema::defaultDatabasePath(), DBSchema::csvArchiveDirectory());
    } else if (kind == QLatin1String("rackDriveWheelDeviation")) {
        result = rackDriveWheelDeviation(db);
    } else if (kind == QLatin1String("rackPhotoCounts")) {
        result = rackPhotoCounts(db);
    } else if (kind == QLatin1String("homepageCurrentDetection")) {
        result = homepageCurrentDetection(db, arg(0).toInt());
    } else if (kind == QLatin1String("wheelRackResultStats") && need(4)) {
        result = wheelRackResultStats(db, arg(0).toString(), arg(1).toString(),
                                      arg(2).toInt(), arg(3).toString());
    } else if (kind == QLatin1String("rackWheelResultStats") && need(5)) {
        result = rackWheelResultStats(db, arg(0).toString(), arg(1).toString(),
                                      arg(2).toInt(), arg(3).toString(), arg(4).toInt());
    } else {
        known = false;
    }

    if (ok) *ok = known;
    return result;
}

} // namespace StatsService
