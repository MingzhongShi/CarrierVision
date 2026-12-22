#pragma once

#include "app/ImageListModel.h"

#include <QPair>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVector>

// 检测记录查询：过滤条件构建、分页查询与图片路径解析。
// 均为无状态函数，可在任意线程使用该线程自己的数据库连接调用。
namespace SearchService {

// 记录查询的公共过滤条件：时间范围、架号、轮号（DRIVE / WALK / 逗号列表 / 单个轮号）
struct RecordFilter {
    QStringList where;
    QVector<QPair<QString, QVariant>> binds;
    // 按日汇总表（record_day_counts）能否回答本条件的计数：时间为整天边界，其余条件只涉及
    // carrier_id / wheel_id / result（两表列名相同，条件原样复用）。加图片名等其他条件时置为 false
    bool summarizable = false;
    QString startDay; // yyyy-MM-dd，空串表示不限
    QString endDay;
    int timeConditions = 0; // where 中 createtime 条件的个数（由汇总表的 day 条件代替）
    QStringList dimWhere;
    QVector<QPair<QString, QVariant>> dimBinds;
    // 同时加到明细条件与汇总条件（只能用 carrier_id / wheel_id / result 列）
    void addDimension(const QString &condition, const QString &name = QString(), const QVariant &value = QVariant())
    {
        where << condition;
        dimWhere << condition;
        if (!name.isEmpty()) {
            binds.append({name, value});
            dimBinds.append({name, value});
        }
    }
    // 只加到明细条件（汇总表无法回答）
    void addDetailOnly(const QString &condition, const QString &name, const QVariant &value)
    {
        where << condition;
        binds.append({name, value});
        summarizable = false;
    }

    QString clause() const { return QStringLiteral(" WHERE ") + where.join(QStringLiteral(" AND ")); }
    void bind(QSqlQuery &query) const
    {
        for (const auto &value : binds) query.bindValue(value.first, value.second);
    }
    // 过滤条件的唯一键（表名 + 条件 + 绑定值），用于缓存总数
    QString cacheKey(const QString &table) const;
};

// 分页查询各阶段耗时（毫秒）：COUNT、数据查询（不含图片查找）、图片路径查找
struct PageTiming {
    bool counted = false;
    bool summarized = false; // 总数来自按日汇总表
    qint64 countMs = 0;
    qint64 dataMs = 0;
    qint64 resolveMs = 0;
};

RecordFilter buildRecordFilter(const QString &startText, const QString &endText, int rackNumber, const QString &wheelNo);

// 按日汇总表统计 filter 命中的 record 条数；汇总表未回填完成或条件不可汇总时返回 -1
qint64 countFromDaySummary(const QSqlDatabase &db, const RecordFilter &filter);

// 按 filter 查询 table（record / alertrecord，列结构相同）的一页并统计总数；COUNT 失败时返回 false。
// knownTotal >= 0 时不执行 COUNT，直接用它作为总数（同一查询翻页）。timing 非空时返回各阶段耗时
bool queryRecordPage(const QSqlDatabase &db, const QString &table, const RecordFilter &filter,
                     int page, int pageSize, const QString &archiveDir, const QString &sourceDir,
                     int &totalCount, QVector<ImageItem> &items, int knownTotal = -1, PageTiming *timing = nullptr);

// 报警轮位汇总、单幅去重原图分页和批量人工处置。所有请求均强制有效日期范围。
// kind: racks / groups / image / handled / falseAlarm；page 为从 1 开始的图像页号。
// racks 支持 rack=0 汇总全部架号；groups 支持 wheel=0 汇总全部轮位，其他值保留轮系筛选。
// operatorName 只用于处置（handled / falseAlarm），随处置记录写入日志。
QVariantMap alertOperation(const QSqlDatabase &db, const QString &kind,
                          const QString &start, const QString &end, int rack, int wheel,
                          int page, const QString &archiveDir, const QString &sourceDir,
                          const QString &operatorName = QString());

// "OK"/"1" -> 1，"NG"/"0" -> 0；其余返回 false
bool parseResultFilter(const QString &text, int &result);

// 在图像目录、源目录及程序目录下的 images / archive 中按图片名查找；只返回已确认存在的绝对路径，找不到返回空串
QString resolveImagePath(const QString &rawName, const QString &archiveDir, const QString &sourceDir);
// 依次查找：记录中的实际落盘路径 image_path、归档目录下记录日期（及前后一天）的 yyyy-MM-dd 子目录、
// 各图像根目录。不存在的目录 60 秒内只确认一次；找不到的图片 2 分钟内不重复查找（查找条件变化时除外）。
QString resolveRecordImage(const QString &imagePath, const QString &imageName,
                           const QString &archiveDir, const QString &sourceDir,
                           const QString &createTime = QString());
// FTP 存入新图片后调用：作废该文件名的"未找到"缓存，并标记其所在目录存在
void noteImageStored(const QString &filePath);
// 清空图片查找缓存（更换图像目录或测试时使用）
void clearImageLookupCache();
// NAS 归档目录：本地图像目录中找不到的图片，按相对图像目录的路径（日期子目录/文件名）再到此目录查找。
// 空串表示未配置。所有线程共用，设置时会清空查找缓存
void setNasImageRoot(const QString &root);
QString nasImageRoot();

// 某架号某轮位最新一条检测记录及其图像：filePath（找不到落盘文件时为图片名）、fileName、time、result；
// 无记录或参数越界时返回空 map。会访问磁盘确认图片位置，只应在后台线程调用。
QVariantMap latestWheelImage(const QSqlDatabase &db, int rackNumber, int wheelNumber,
                             const QString &archiveDir, const QString &sourceDir);

// 热力图像：50 个架号各自最近一轮检测的 12 个相机图像，固定返回 50 组、每组 12 项（CAM 01 ~ CAM 12）。
// 一轮 = 该架号最新记录往前 IngestCoordinator::kSameCarrierMergeSecs 秒内的记录（两次触发各 6 个相机）；
// 每个相机取本轮最新的图像，该图像覆盖的任一轮 NG 则该相机 NG。
// 架项：rack、time、status（none / ok / ng）、cameraCount、imageCount、ngCount、images；
// 图像项：cameraId、hasRecord、hasImage、result、time、fileName、fileUrl、wheels（"轮1 OK 125.4mm" 列表）。
QVariantList latestRoundImages(const QSqlDatabase &db, const QString &archiveDir, const QString &sourceDir);

} // namespace SearchService
