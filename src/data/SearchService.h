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

    QString clause() const { return QStringLiteral(" WHERE ") + where.join(QStringLiteral(" AND ")); }
    void bind(QSqlQuery &query) const
    {
        for (const auto &value : binds) query.bindValue(value.first, value.second);
    }
};

RecordFilter buildRecordFilter(const QString &startText, const QString &endText, int rackNumber, const QString &wheelNo);

// 按 filter 查询 table（record / alertrecord，列结构相同）的一页并统计总数；COUNT 失败时返回 false
bool queryRecordPage(const QSqlDatabase &db, const QString &table, const RecordFilter &filter,
                     int page, int pageSize, const QString &archiveDir, const QString &sourceDir,
                     int &totalCount, QVector<ImageItem> &items);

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
