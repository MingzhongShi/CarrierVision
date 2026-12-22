// AppController：历史数据清理、存储空间监控、每日备份与周报等定时任务。
#include "app/AppController.h"
#include "app/AppControllerInternal.h"
#include "data/DbSchema.h"
#include "common/AppLogger.h"

#include "common/AgcUtils.h"
#include "ingest/ImageIngest.h"
#include "data/ArchiveMaintenance.h"
#include "data/StatsService.h"
#include "data/WeeklyReport.h"
#include "data/DatabaseGuard.h"
#include "data/SearchService.h"
#include "data/SettingsStore.h"
#include "ingest/IngestCoordinator.h"
#include "common/StorageMonitor.h"
#include "common/ImageExport.h"
#include <iostream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QHostAddress>
#include <QCoreApplication>
#include <QDirIterator>
#include <QElapsedTimer>

#include <algorithm>
#include <utility>
#include <limits>

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QSqlRecord>
#include <QSettings>
#include <QTime>
#include <QStandardItemModel>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QClipboard>
#include <QUrl>
#include <QWindow>
#include <QImageReader>
#include <QStandardPaths>
#include <QUuid>
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QtConcurrent/QtConcurrentRun>
#include <QThread>
#include <QScopeGuard>


using AppControllerInternal::getThreadDatabase;
using AppControllerInternal::kMaxPageSize;
using AppControllerInternal::legacyFtpLogPrefix;

namespace {

void removeExpiredLegacyFtpLogs(int keepDays)
{
    const QDateTime cutoff = QDateTime::currentDateTime().addDays(-keepDays);
    const QDir logDir(AppLogger::getLogDirectory());
    for (const QFileInfo &file : logDir.entryInfoList({legacyFtpLogPrefix() + QStringLiteral("*.log")}, QDir::Files)) {
        if (file.lastModified() < cutoff && QFile::remove(file.absoluteFilePath()))
            LOG_INFO("已自动删除超期的旧 FTP 日志: {}", file.absoluteFilePath().toStdString());
    }
}

bool isSafeArchiveRoot(const QString &path)
{
    const QFileInfo info(path);
    const QString clean = QDir::cleanPath(info.absoluteFilePath());
    if (clean.isEmpty() || info.isSymbolicLink()) return false;
    const QString root = QDir::cleanPath(QDir(clean).rootPath());
    const QString home = QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
    const QString appDir = QDir::cleanPath(QCoreApplication::applicationDirPath());
    if (clean == root || clean == home || clean == appDir) return false;
    return QFileInfo(QDir(clean).filePath(QStringLiteral(".carriervision-images"))).isFile()
        || QFileInfo(QDir(clean).filePath(QStringLiteral(".carriervision-archive"))).isFile();
}

struct MaintenanceRequest {
    QString archiveRoot;
    QStringList managedRoots;
    QStringList storagePaths;
    int keepDays = 90;
    int logKeepDays = 30;
    bool emergency = false;
    int recoverPercent = 10;
    QString csvArchiveDir; // 为空时不归档
    QString dbPath;
    QString nasRoot;       // NAS 归档目录（已移过去的图片随记录过期一并删除）；为空时不处理
};

struct MaintenanceResult {
    bool ok = true;
    QString error;
    int records = 0;
    int files = 0;
    int orphans = 0;
    int skippedUnsafe = 0;
    int requests = 0;
    int archived = 0;
    int effectiveKeepDays = 0;
    bool compacted = false;
    DatabaseGuard::CompactResult compact;
    double freePercent = 100.0;
    qint64 cleanupMs = 0;   // 过期记录、图片与孤儿图片清理
    qint64 compactMs = 0;   // WAL 截断与空闲页回收
};

constexpr int kQuickCheckIntervalDays = 7;            // 整库 quick_check 每周一次；每日备份本身已完整读一遍库

constexpr int kMinKeepDaysInEmergency = 7;  // 决策 D3：紧急清理最少保留最近 7 天
constexpr int kOrphanGraceDays = 7;          // 决策 D3：孤儿图片超过保留期 7 天后删除
constexpr int kMaxBatchesPerRun = 200;       // 单次运行最多 200 批（约 10 万组），其余留到下次

// 在维护线程执行：按批清理到没有更多过期数据为止，再清理孤儿图片与旧日志。
// 紧急模式下从保留天数开始逐步缩短，直到剩余空间恢复到 recoverPercent 或只剩最近 7 天。
MaintenanceResult runMaintenance(const MaintenanceRequest &request)
{
    MaintenanceResult result;
    QElapsedTimer timer;
    timer.start();
    QSqlDatabase db = getThreadDatabase();
    // NAS 上带归档标记的目录才允许删除其中的过期图片；NAS 断开时只按本地处理（访问网络路径放在维护线程）
    QStringList cleanupRoots = request.managedRoots;
    QString nasRoot;
    if (!request.nasRoot.isEmpty()) {
        if (QFileInfo::exists(QDir(request.nasRoot).filePath(QString::fromLatin1(ArchiveMaintenance::kNasMarkerFile)))) {
            nasRoot = request.nasRoot;
            cleanupRoots << nasRoot;
        } else {
            LOG_WARN("[CLEANUP] NAS 归档目录不可访问或未初始化，本次只清理本地图片: {}", request.nasRoot.toStdString());
        }
    }
    auto cleanTo = [&](int keepDays) {
        const QDateTime cutoff = QDateTime::currentDateTime().addDays(-keepDays);
        for (int batch = 0; batch < kMaxBatchesPerRun; ++batch) {
            int removed = 0;
            bool more = false;
            ArchiveMaintenance::CleanupStats stats;
            if (!ArchiveMaintenance::cleanup(db, request.archiveRoot, cleanupRoots, cutoff,
                                             removed, more, result.error, &stats, request.csvArchiveDir, nasRoot)) {
                result.ok = false;
                return;
            }
            result.records += stats.recordsDeleted;
            result.requests += stats.requestsDeleted;
            result.archived += stats.recordsArchived;
            result.files += stats.filesDeleted;
            result.skippedUnsafe += stats.skippedUnsafe;
            if (!more) break;
        }
        QString orphanError;
        result.orphans += ArchiveMaintenance::sweepOrphans(db, request.managedRoots,
            QDateTime::currentDateTime().addDays(-(request.emergency ? keepDays : keepDays + kOrphanGraceDays)),
            5000, orphanError);
        if (!orphanError.isEmpty()) LOG_WARN("[CLEANUP] 孤儿图片清理中断: {}", orphanError.toStdString());
    };

    int keepDays = request.keepDays;
    cleanTo(keepDays);
    result.freePercent = StorageMonitor::lowest(request.storagePaths).freePercent;
    while (request.emergency && result.ok && result.freePercent < request.recoverPercent
           && keepDays > kMinKeepDaysInEmergency) {
        keepDays = qMax(kMinKeepDaysInEmergency, keepDays - qMax(1, (keepDays - kMinKeepDaysInEmergency) / 4));
        LOG_WARN("[CLEANUP] 紧急清理：剩余空间 {:.1f}% 低于 {}%，临时缩短保留期至 {} 天",
                 result.freePercent, request.recoverPercent, keepDays);
        cleanTo(keepDays);
        result.freePercent = StorageMonitor::lowest(request.storagePaths).freePercent;
    }
    result.effectiveKeepDays = keepDays;
    // 日志清理与数据库无关，数据库清理失败时也照常执行
    AppLogger::cleanupLogsOlderThanDays(request.logKeepDays);
    result.cleanupMs = timer.restart();

    // 删除之后回收空闲页并把 WAL 写回主库、截断
    QString compactError;
    result.compacted = DatabaseGuard::compact(db, request.dbPath, result.compact, compactError);
    if (!result.compacted) LOG_WARN("[DB] 空间回收未完成: {}", compactError.toStdString());
    result.compactMs = timer.elapsed();
    return result;
}

} // namespace

void AppController::triggerCleanup()
{
    startMaintenance(false);
}

void AppController::startMaintenance(bool emergency)
{
    if (m_cleanupRunning) {
        LOG_INFO("历史数据清理任务正在执行，忽略重复触发");
        return;
    }
    MaintenanceRequest request;
    request.emergency = emergency;
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        request.keepDays = qBound(1, DBSchema::getConfigInt(db, "cleanup/keepDays", 90), 3650);
        request.logKeepDays = qBound(1, DBSchema::getConfigInt(db, "cleanup/logKeepDays", 30), 3650);
        request.recoverPercent = qBound(1, DBSchema::getConfigInt(db, "storage/warnPercent", 10), 90);
        if (DBSchema::getConfigBool(db, "cleanup/archiveCsv", true))
            request.csvArchiveDir = DBSchema::csvArchiveDirectory();
        request.nasRoot = DBSchema::getConfig(db, "nas/rootDirectory").trimmed();
    }
    request.dbPath = DBSchema::defaultDatabasePath();

    LOG_INFO("执行{}历史数据清理任务: 图像保留天数={} 天, 日志保留天数={} 天",
             emergency ? "紧急" : "", request.keepDays, request.logKeepDays);

    request.archiveRoot = m_archiveDirectory.isEmpty()
        ? (QCoreApplication::applicationDirPath() + QDir::separator() + QStringLiteral("images"))
        : m_archiveDirectory;
    if (!isSafeArchiveRoot(request.archiveRoot)) {
        setStatusMessage(QStringLiteral("已拒绝清理未标记或危险的图像目录: %1").arg(request.archiveRoot));
        return;
    }

    // Restore legacy directory staging conservatively; never recursively delete it.
    QDir archive(request.archiveRoot);
    const auto staged = QDir(archive.filePath(".cleanup_staging")).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const auto &entry : staged) {
        const QString name = entry.fileName();
        if (name.size() <= 37 || name.at(name.size() - 37) != u'_') continue;
        const QString original = archive.filePath(name.left(name.size() - 37));
        if (QFileInfo::exists(original) || !QDir().rename(entry.absoluteFilePath(), original)) {
            setStatusMessage(QStringLiteral("清理中止：旧隔离目录需要恢复: %1").arg(entry.absoluteFilePath()));
            return;
        }
    }
    request.managedRoots = {request.archiveRoot};
    request.storagePaths = storagePaths();

    // 数据库与文件删除在维护线程用独立连接执行，避免阻塞界面与上传处理
    m_cleanupRunning = true;
    (void)QtConcurrent::run(&m_maintenancePool, [this, request]() {
        const MaintenanceResult result = runMaintenance(request);
        QMetaObject::invokeMethod(this, [this, request, result]() {
            m_cleanupRunning = false;
            LOG_INFO("{}清理用时 {} ms，空间回收用时 {} ms", request.emergency ? "紧急" : "",
                     result.cleanupMs, result.compactMs);
            if (!result.ok) {
                LOG_ERROR("{}清理未完成（已删除记录 {} 条、图片 {} 张）: {}", request.emergency ? "紧急" : "",
                          result.records, result.files, result.error.toStdString());
                setStatusMessage(QStringLiteral("清理未完成: %1").arg(result.error));
                return;
            }
            removeExpiredLegacyFtpLogs(request.logKeepDays);
            LOG_INFO("{}清理完成: 删除记录 {} 条（其中归档 CSV {} 条）, 图片 {} 张, 孤儿图片 {} 张, 路径异常仅删记录 {} 组, 过期重发去重记录 {} 条, 剩余空间 {:.1f}%",
                     request.emergency ? "紧急" : "", result.records, result.archived, result.files, result.orphans,
                     result.skippedUnsafe, result.requests, result.freePercent);
            if (result.compacted) {
                const auto &c = result.compact;
                LOG_INFO("[DB] 空间回收: 库 {:.1f} MB -> {:.1f} MB, 空闲页 {} -> {}, WAL {:.1f} MB -> {:.1f} MB{}",
                         c.fileBytesBefore / 1048576.0, c.fileBytesAfter / 1048576.0, c.freePagesBefore, c.freePagesAfter,
                         c.walBytesBefore / 1048576.0, c.walBytesAfter / 1048576.0,
                         c.checkpointed ? "" : "（有查询占用，WAL 未能截断，明天重试）");
            }
            if (result.skippedUnsafe > 0)
                LOG_WARN("清理发现 {} 组图片路径不在图像目录内（已删除记录、保留文件），请检查客户端 imageName", result.skippedUnsafe);
            if (request.emergency && result.effectiveKeepDays < request.keepDays)
                LOG_WARN("紧急清理已临时将保留期缩短至 {} 天以释放空间", result.effectiveKeepDays);
            setStatusMessage(QStringLiteral("%1清理完成：记录 %2 条、图片 %3 张、孤儿图片 %4 张")
                                 .arg(request.emergency ? QStringLiteral("紧急") : QString())
                                 .arg(result.records).arg(result.files).arg(result.orphans));
            checkStorage();
            warmQueryCache(QStringLiteral("清理之后"));
        }, Qt::QueuedConnection);
    });
}

// 查询缓存预热：现场库最近 7 天的时间覆盖索引约 7700 个叶子页，分散在整个库文件中；夜间备份（VACUUM INTO）
// 和图片写入把它们挤出系统文件缓存后，当天第一次查询要在机械盘上随机读几千次（1～2 分钟）。
// 维护完成后和每 30 分钟在后台执行一次数据查询页默认条件（最近 7 天、全部架号与轮位）的 COUNT，
// 让这些索引页留在系统缓存中。只有一个后台线程、独立连接、最低优先级；与用户查询互斥：有用户查询时跳过本次，
// 预热进行中开始的用户查询等它结束（它读的正是用户查询要读的页）。不跨次持有读事务
void AppController::warmQueryCache(const QString &reason)
{
    if (m_shuttingDown.load() || m_warmRunning.exchange(true)) return;
    (void)QtConcurrent::run(&m_warmPool, [this, reason]() {
        QThread::currentThread()->setPriority(QThread::LowestPriority);
        const auto done = qScopeGuard([this]() { m_warmRunning = false; });
        if (!m_queryGate.tryLockForWrite()) {
            LOG_INFO("查询缓存预热（{}）跳过：有用户查询正在执行", reason.toStdString());
            return;
        }
        const auto unlock = qScopeGuard([this]() { m_queryGate.unlock(); });
        QSqlDatabase db = getThreadDatabase();
        if (!db.isValid() || !db.isOpen()) return;
        const QDate today = QDate::currentDate();
        const SearchService::RecordFilter filter = SearchService::buildRecordFilter(
            today.addDays(-6).toString(Qt::ISODate), today.toString(Qt::ISODate), 0, QString());
        QElapsedTimer timer;
        timer.start();
        qint64 count = -1;
        {
            QSqlQuery q(db);
            if (q.prepare(QStringLiteral("SELECT COUNT(*) FROM record") + filter.clause())) {
                filter.bind(q);
                if (q.exec() && q.next()) count = q.value(0).toLongLong();
            }
            if (count < 0) LOG_WARN("查询缓存预热失败: {}", q.lastError().text().toStdString());
            q.finish(); // 读完立即结束语句，不留读事务
        }
        const qint64 elapsed = timer.elapsed();
        if (count < 0) return;
        LOG_INFO("查询缓存预热（{}）: 最近 7 天 {} 条记录，COUNT 用时 {} ms", reason.toStdString(), count, elapsed);
        if (elapsed > 10'000)
            LOG_WARN("查询缓存预热用时 {} ms（超过 10 秒）：数据库所在磁盘很慢（可能是机械盘或盘被占满 I/O），"
                     "首次查询会同样缓慢，建议把数据库放到固态盘", elapsed);
    });
}

void AppController::startDayCountsBackfill()
{
    if (m_shuttingDown.load() || m_dayCountsReady.load() || m_dayCountsBackfillRunning.exchange(true)) return;
    (void)QtConcurrent::run(&m_maintenancePool, [this]() {
        const auto done = qScopeGuard([this]() { m_dayCountsBackfillRunning = false; });
        QSqlDatabase db = getThreadDatabase();
        if (!db.isValid() || !db.isOpen()) return;
        if (DBSchema::dayCountsReady(db)) {
            m_dayCountsReady = true;
            return;
        }
        QThread::currentThread()->setPriority(QThread::LowPriority);
        LOG_INFO("按日汇总表开始后台回填（完成前数据页与统计页按明细 COUNT）");
        QElapsedTimer timer;
        timer.start();
        const DBSchema::DayCountsBackfill result = DBSchema::backfillDayCounts(db, &m_shuttingDown);
        QThread::currentThread()->setPriority(QThread::NormalPriority);
        if (!result.ok) {
            LOG_WARN("按日汇总表回填中断（已处理 {} 天，用时 {} ms），30 分钟后重试: {}", result.days, timer.elapsed(),
                     result.error.toStdString());
            return;
        }
        if (!result.done) {
            LOG_INFO("按日汇总表回填因退出暂停（已处理 {} 天），下次启动继续", result.days);
            return;
        }
        m_dayCountsReady = true;
        LOG_INFO("按日汇总表回填完成：{} 天，用时 {} ms", result.days, timer.elapsed());
    });
}

QStringList AppController::storagePaths() const
{
    return {m_archiveDirectory, QFileInfo(DBSchema::defaultDatabasePath()).absolutePath(),
            AppLogger::getLogDirectory()};
}

void AppController::scheduleIntegrityCheck()
{
    const QString dbPath = DBSchema::defaultDatabasePath();
    (void)QtConcurrent::run(&m_maintenancePool, [this, dbPath]() {
        QElapsedTimer timer;
        timer.start();
        QSqlDatabase db = getThreadDatabase();
        QString detail;
        const bool healthy = db.isOpen() && DatabaseGuard::quickCheck(db, detail);
        if (!db.isOpen()) detail = QStringLiteral("后台数据库连接不可用");
        const qint64 elapsed = timer.elapsed();
        QMetaObject::invokeMethod(this, [this, dbPath, healthy, detail, elapsed]() {
            if (healthy) {
                LOG_INFO("[DB] 异常退出后的完整性检查通过，用时 {} ms", elapsed);
                return;
            }
            QFile marker(DatabaseGuard::corruptMarkerPath(dbPath));
            if (marker.open(QIODevice::WriteOnly)) marker.write(detail.toUtf8());
            LOG_CRITICAL("[DB] 异常退出后的完整性检查失败: {}；请尽快重启程序，启动时将自动从备份恢复", detail.toStdString());
            setStatusMessage(QStringLiteral("数据库完整性检查失败，请尽快重启程序以自动恢复"));
        }, Qt::QueuedConnection);
    });
}

void AppController::checkStorage()
{
    int warn = 10, rejectUploads = 5, rejectData = 2;
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        warn = qBound(1, DBSchema::getConfigInt(db, "storage/warnPercent", 10), 90);
        rejectUploads = qBound(1, DBSchema::getConfigInt(db, "storage/rejectUploadsPercent", 5), warn);
        rejectData = qBound(1, DBSchema::getConfigInt(db, "storage/rejectDataPercent", 2), rejectUploads);
    }
    const StorageMonitor::Usage usage = StorageMonitor::lowest(storagePaths());
    if (!usage.valid) return;
    const StorageMonitor::Level level = StorageMonitor::levelFor(usage.freePercent, warn, rejectUploads, rejectData);
    const bool changed = level != m_storageLevel;
    m_storageLevel = level;
    m_storageStatus = QVariantMap{
        {QStringLiteral("level"), StorageMonitor::levelName(level)},
        {QStringLiteral("path"), usage.path},
        {QStringLiteral("freeBytes"), usage.freeBytes},
        {QStringLiteral("totalBytes"), usage.totalBytes},
        {QStringLiteral("freePercent"), usage.freePercent},
    };
    emit storageStatusChanged();
    m_ftpService->setAcceptUploads(level < StorageMonitor::Level::RejectUploads);

    if (changed) {
        const QString text = QStringLiteral("%1 所在分区剩余 %2%（%3 GB）")
                                 .arg(usage.path).arg(usage.freePercent, 0, 'f', 1)
                                 .arg(usage.freeBytes / 1024.0 / 1024.0 / 1024.0, 0, 'f', 1);
        switch (level) {
        case StorageMonitor::Level::Ok:
            LOG_INFO("存储空间恢复正常: {}", text.toStdString());
            break;
        case StorageMonitor::Level::Warn:
            LOG_WARN("存储空间不足 {}%: {}", warn, text.toStdString());
            break;
        case StorageMonitor::Level::RejectUploads:
            LOG_ERROR("存储空间低于 {}%，已暂停接收 FTP 上传: {}", rejectUploads, text.toStdString());
            break;
        case StorageMonitor::Level::RejectData:
            LOG_ERROR("存储空间低于 {}%，已暂停 FTP 上传与 TCP 入库: {}", rejectData, text.toStdString());
            break;
        }
        if (level != StorageMonitor::Level::Ok)
            setStatusMessage(QStringLiteral("存储空间不足：%1").arg(text));
    }
    // 空间无法恢复时（如被其他程序占满）不必每分钟重跑，至少间隔 10 分钟，等级恶化时立即执行
    const bool worsened = changed && level >= StorageMonitor::Level::RejectUploads;
    if (level >= StorageMonitor::Level::RejectUploads && !m_cleanupRunning
        && (worsened || !m_lastEmergencyCleanup.isValid()
            || m_lastEmergencyCleanup.secsTo(QDateTime::currentDateTime()) >= 600)) {
        m_lastEmergencyCleanup = QDateTime::currentDateTime();
        startMaintenance(true);
    }
}

QVariantMap AppController::storageStatus() const
{
    return m_storageStatus;
}

int AppController::cleanupKeepDays() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfigInt(db, "cleanup/keepDays", 90);
}

int AppController::cleanupLogKeepDays() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfigInt(db, "cleanup/logKeepDays", 30);
}

int AppController::cleanupRunHour() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfigInt(db, "cleanup/runHour", 1);
}

void AppController::setCleanupKeepDays(int days)
{
    days = qBound(1, days, 3650);
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "cleanup/keepDays", QString::number(days));
    }
    LOG_DEBUG("设置图像清理保留天数: {} 天", days);
}

void AppController::setCleanupLogKeepDays(int days)
{
    days = qBound(1, days, 3650);
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "cleanup/logKeepDays", QString::number(days));
    }
    LOG_DEBUG("设置日志清理保留天数: {} 天", days);
}

bool AppController::cleanupArchiveCsv() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfigBool(db, "cleanup/archiveCsv", true);
}

void AppController::setCleanupArchiveCsv(bool enabled)
{
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "cleanup/archiveCsv", enabled ? QStringLiteral("true") : QStringLiteral("false"));
    }
    LOG_INFO("设置过期记录删除前归档 CSV: {}", enabled ? "开启" : "关闭");
}

void AppController::openCsvArchiveDirectory()
{
    const QString dir = DBSchema::csvArchiveDirectory();
    QDir().mkpath(dir);
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void AppController::setCleanupRunHour(int hour)
{
    hour = qBound(0, hour, 23);
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "cleanup/runHour", QString::number(hour));
    }
    LOG_DEBUG("设置清理执行时间点: 每天 {} 时", hour);
}

// 每分钟检查一次定时任务：与 system_config 中记录的上次执行日期比较，
// 不受系统改时间、休眠唤醒影响，程序关闭期间错过的任务会在启动后补跑
namespace {
// 首次迁移图片路径前另存一份备份：不参与每日备份轮换（只保留 3 份），迁移出问题时可随时用它回滚。
// 已存在则保留最早的那份。先写临时文件再改名，避免留下复制了一半的文件
bool keepPreMigrationBackup(const QString &backupPath, const QString &backupDir, QString &error)
{
    const QString target = QDir(backupDir).filePath(QStringLiteral("before-image-path-relative.db"));
    if (QFileInfo::exists(target)) return true;
    const QString temp = target + QStringLiteral(".partial");
    QFile::remove(temp);
    if (!QFile::copy(backupPath, temp) || !QFile::rename(temp, target)) {
        QFile::remove(temp);
        error = QStringLiteral("无法复制 %1 到 %2").arg(backupPath, target);
        return false;
    }
    LOG_INFO("[DB] 已保存图片路径迁移前的数据库备份: {}", target.toStdString());
    return true;
}
} // namespace

void AppController::runScheduledTasks()
{
    const QDateTime now = QDateTime::currentDateTime();
    const QString today = now.date().toString(Qt::ISODate);
    const QDate thisMonday = now.date().addDays(1 - now.date().dayOfWeek());
    const QString lastWeek = thisMonday.addDays(-7).toString(Qt::ISODate);
    int runHour = 1;
    QString lastCleanup;
    QString lastReport;
    QString lastBackup;
    QString lastQuickCheck;
    bool nasEnabled = false;
    QString lastNas;
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        runHour = qBound(0, DBSchema::getConfigInt(db, "cleanup/runHour", 1), 23);
        lastCleanup = DBSchema::getConfig(db, "cleanup/lastRunDate");
        lastReport = DBSchema::getConfig(db, "report/lastWeek");
        lastBackup = DBSchema::getConfig(db, "db/lastBackupDate");
        lastQuickCheck = DBSchema::getConfig(db, "db/lastQuickCheckDate");
        nasEnabled = DBSchema::getConfigBool(db, "nas/enabled", false);
        lastNas = DBSchema::getConfig(db, "nas/lastRunDate");
    }

    if (now.time().hour() >= runHour)
        runDailyMaintenance(now, today, lastCleanup, lastBackup, lastQuickCheck, nasEnabled, lastNas);

    // 周报：上周的报表在本周一 00:10 之后生成一次；与清理共用维护线程，串行执行
    if (lastReport != lastWeek && now >= QDateTime(thisMonday, QTime(0, 10)) && !m_reportRunning) {
        m_reportRunning = true;
        const QDate monday = thisMonday.addDays(-7);
        (void)QtConcurrent::run(&m_maintenancePool, [this, monday, lastWeek]() {
            const bool ok = WeeklyReport::generateForWeek(getThreadDatabase(), monday);
            QMetaObject::invokeMethod(this, [this, ok, lastWeek]() {
                m_reportRunning = false;
                if (!ok) return; // 失败时下一分钟重试
                QMutexLocker locker(&m_dbMutex);
                QSqlDatabase db = QSqlDatabase::database();
                DBSchema::setConfig(db, "report/lastWeek", lastWeek);
            }, Qt::QueuedConnection);
        });
    }
}

void AppController::runDailyMaintenance(const QDateTime &now, const QString &today, const QString &lastCleanup,
                                        const QString &lastBackup, const QString &lastQuickCheck,
                                        bool nasEnabled, const QString &lastNas)
{
    if (lastCleanup != today && !m_cleanupRunning) {
        {
            QMutexLocker locker(&m_dbMutex);
            QSqlDatabase db = QSqlDatabase::database();
            DBSchema::setConfig(db, "cleanup/lastRunDate", today);
        }
        triggerCleanup();
    }

    // NAS 归档：与清理同一时段每天一次；NAS 断开等原因未完成时每小时重试，直到当天完成
    if (!m_nasRunning && (!m_lastNasAttempt.isValid() || m_lastNasAttempt.secsTo(now) >= 3600)) {
        if (nasEnabled && lastNas != today) startNasArchive(false);
    }

    // 数据库备份每天一次，整库完整性检查（quick_check，现场库约 100 秒）每周一次：
    // VACUUM INTO 备份要完整读一遍库，读到损坏页同样会失败，日常已能发现问题。在维护线程串行执行
    if (lastBackup != today && !m_backupRunning) {
        m_backupRunning = true;
        const QString dbPath = DBSchema::defaultDatabasePath();
        const QString backupDir = QFileInfo(dbPath).absolutePath() + QStringLiteral("/backup");
        const bool lowDisk = m_storageLevel >= StorageMonitor::Level::Warn;
        const QString imageRoot = m_archiveDirectory;
        const QDate lastCheckDay = QDate::fromString(lastQuickCheck, Qt::ISODate);
        const bool runQuickCheck = !lastCheckDay.isValid() || lastCheckDay.daysTo(now.date()) >= kQuickCheckIntervalDays
                                   || lastCheckDay > now.date();
        (void)QtConcurrent::run(&m_maintenancePool, [this, dbPath, backupDir, lowDisk, today, imageRoot, runQuickCheck]() {
            QSqlDatabase db = getThreadDatabase();
            QString detail;
            QElapsedTimer timer;
            timer.start();
            bool healthy = !runQuickCheck || DatabaseGuard::quickCheck(db, detail);
            qint64 checkMs = timer.restart();
            QString backupError, backupPath;
            const bool backedUp = healthy && !lowDisk && DatabaseGuard::backup(db, backupDir, 3, backupError, &backupPath);
            const qint64 backupMs = timer.restart();
            // 本周不做例行检查时，备份失败（可能读到损坏页）立即补做一次检查，损坏仍能当天发现
            bool checked = runQuickCheck;
            if (!checked && !lowDisk && !backedUp) {
                healthy = DatabaseGuard::quickCheck(db, detail);
                checkMs = timer.elapsed();
                checked = true;
            }
            // 旧库图片路径改存相对路径：只在当天备份成功之后进行，分批执行、可中断续跑（见 ArchiveMaintenance）
            ArchiveMaintenance::ImagePathMigration migration;
            bool migrationRan = false;
            QString keepError;
            if (backedUp && !imageRoot.isEmpty()
                && !DBSchema::getConfigBool(db, QString::fromLatin1(ArchiveMaintenance::kImagePathMigrationDoneKey), false)) {
                if (keepPreMigrationBackup(backupPath, backupDir, keepError)) {
                    migration = ArchiveMaintenance::migrateImagePathsToRelative(db, imageRoot, &m_shuttingDown);
                    migrationRan = true;
                }
            }
            QMetaObject::invokeMethod(this, [=]() {
                if (checked) LOG_INFO("[DB] 完整性检查（quick_check）用时 {} ms", checkMs);
                if (!lowDisk) LOG_INFO("[DB] 每日备份用时 {} ms", backupMs);
                if (!keepError.isEmpty())
                    LOG_ERROR("[DB] 保存迁移前备份失败，暂不迁移图片路径: {}", keepError.toStdString());
                if (migrationRan && !migration.ok)
                    LOG_ERROR("[DB] 图片路径迁移中断（已完成部分保留，明天从断点继续）: {}", migration.error.toStdString());
                else if (migrationRan && migration.done)
                    LOG_INFO("[DB] 图片路径已全部改存为相对图像目录的路径：本次改写 {} 条（{} 批）", migration.converted, migration.batches);
                else if (migrationRan)
                    LOG_INFO("[DB] 图片路径迁移暂停（程序退出），本次改写 {} 条，下次从断点继续", migration.converted);
                m_backupRunning = false;
                if (!healthy) {
                    // 运行中无法替换数据库：标记后由下次启动自动检查并从备份恢复
                    QFile marker(DatabaseGuard::corruptMarkerPath(dbPath));
                    if (marker.open(QIODevice::WriteOnly)) marker.write(detail.toUtf8());
                    LOG_CRITICAL("[DB] 数据库完整性检查失败: {}；请尽快重启程序，启动时将自动从备份恢复", detail.toStdString());
                    setStatusMessage(QStringLiteral("数据库完整性检查失败，请尽快重启程序以自动恢复"));
                    return;
                }
                if (lowDisk) LOG_WARN("[DB] 存储空间不足，跳过今日数据库备份");
                else if (!backedUp) { LOG_ERROR("[DB] 数据库备份失败: {}", backupError.toStdString()); return; }
                else LOG_INFO("[DB] {}已备份到 {}", checked ? "数据库检查通过，" : "", backupPath.toStdString());
                {
                    QMutexLocker locker(&m_dbMutex);
                    QSqlDatabase mainDb = QSqlDatabase::database();
                    if (checked) DBSchema::setConfig(mainDb, "db/lastQuickCheckDate", today);
                    DBSchema::setConfig(mainDb, "db/lastBackupDate", today);
                }
                warmQueryCache(QStringLiteral("备份之后"));
            }, Qt::QueuedConnection);
        });
    }
}

QVariantList AppController::weeklyReports()
{
    QVariantList out;
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) return out;
    QSqlQuery q(db);
    if (!q.exec("SELECT createtime, drivers_filename, deformed_filename FROM weekly_reports ORDER BY createtime DESC")) return out;
    while (q.next()){
        QVariantMap m;
        m[QStringLiteral("createtime")] = q.value(0).toString();
        m[QStringLiteral("drivers_filename")] = q.value(1).toString();
        m[QStringLiteral("deformed_filename")] = q.value(2).toString();
        out.append(m);
    }
    return out;
}

void AppController::openReportFile(const QString &fileName)
{
    if (fileName.isEmpty() || QFileInfo(fileName).fileName() != fileName
        || fileName.contains(u'/') || fileName.contains(u'\\')) return;
    const QString path = QDir(QCoreApplication::applicationDirPath() + QDir::separator() + "data")
                             .filePath(fileName);
    QFileInfo fi(path);
    if (!fi.exists()) {
        LOG_WARN("打开报表文件失败，目标文件不存在: {}", path.toStdString());
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

// ========== NAS 归档 ==========

bool AppController::nasArchiveEnabled() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfigBool(db, "nas/enabled", false);
}

QString AppController::nasArchiveDirectory() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return DBSchema::getConfig(db, "nas/rootDirectory");
}

int AppController::nasKeepLocalDays() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return qBound(1, DBSchema::getConfigInt(db, "nas/keepLocalDays", 20), 3650);
}

QString AppController::setNasArchiveEnabled(bool enabled)
{
    if (enabled) {
        const QString error = ArchiveMaintenance::validateNasRoot(m_archiveDirectory, nasArchiveDirectory());
        if (!error.isEmpty()) return error;
    }
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "nas/enabled", enabled ? QStringLiteral("true") : QStringLiteral("false"));
        // 重新开启或改设置后当天可以再跑一次
        DBSchema::setConfig(db, "nas/lastRunDate", QString());
    }
    m_lastNasAttempt = {};
    LOG_INFO("[NAS] 设置图片按天数归档到 NAS: {}", enabled ? "开启" : "关闭");
    return QString();
}

QString AppController::setNasArchiveDirectory(const QString &path)
{
    QString cleaned = path.trimmed();
    if (!cleaned.isEmpty()) {
        const QString error = ArchiveMaintenance::validateNasRoot(m_archiveDirectory, cleaned);
        if (!error.isEmpty()) return error;
        cleaned = QDir::toNativeSeparators(QDir::cleanPath(QDir::fromNativeSeparators(cleaned)));
    } else if (nasArchiveEnabled()) {
        return QStringLiteral("请先关闭 NAS 归档再清空目录");
    }
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "nas/rootDirectory", cleaned);
        DBSchema::setConfig(db, "nas/lastRunDate", QString());
    }
    m_lastNasAttempt = {};
    SearchService::setNasImageRoot(cleaned);
    LOG_INFO("[NAS] 设置 NAS 归档目录: {}", cleaned.toStdString());
    return QString();
}

void AppController::setNasKeepLocalDays(int days)
{
    days = qBound(1, days, 3650);
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        DBSchema::setConfig(db, "nas/keepLocalDays", QString::number(days));
        DBSchema::setConfig(db, "nas/lastRunDate", QString());
    }
    m_lastNasAttempt = {};
    LOG_INFO("[NAS] 设置图片本地保留天数: {} 天", days);
}

QString AppController::triggerNasArchive()
{
    return startNasArchive(true);
}

void AppController::openNasArchiveDirectory()
{
    const QString dir = nasArchiveDirectory();
    if (!dir.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(QDir::fromNativeSeparators(dir)));
}

QString AppController::startNasArchive(bool manual)
{
    if (m_nasRunning) return QStringLiteral("NAS 归档正在进行");
    QString nasRoot;
    int keepLocalDays = 20;
    int cleanupKeepDays = 90;
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        nasRoot = DBSchema::getConfig(db, "nas/rootDirectory").trimmed();
        keepLocalDays = qBound(1, DBSchema::getConfigInt(db, "nas/keepLocalDays", 20), 3650);
        cleanupKeepDays = qBound(1, DBSchema::getConfigInt(db, "cleanup/keepDays", 90), 3650);
    }
    if (nasRoot.isEmpty()) return QStringLiteral("未设置 NAS 归档目录");
    const QString localRoot = m_archiveDirectory;
    const QDate today = QDate::currentDate();
    // 保留最近 keepLocalDays 天（含今天）在本地；超过图片保留期限的日期目录即将被清理，不再移动
    const QDate moveBefore = today.addDays(-(keepLocalDays - 1));
    const QDate skipBefore = today.addDays(-cleanupKeepDays);

    m_nasRunning = true;
    m_lastNasAttempt = QDateTime::currentDateTime();
    m_nasStatus = QStringLiteral("正在把 %1 之前的图片移到 NAS…").arg(moveBefore.toString(Qt::ISODate));
    emit nasArchiveChanged();
    LOG_INFO("[NAS] {}开始归档：本地保留 {} 天，移动 {} 之前的日期目录，{} -> {}", manual ? "手动" : "",
             keepLocalDays, moveBefore.toString(Qt::ISODate).toStdString(),
             localRoot.toStdString(), nasRoot.toStdString());

    (void)QtConcurrent::run(&m_nasPool, [this, localRoot, nasRoot, moveBefore, skipBefore, today]() {
        QElapsedTimer timer;
        timer.start();
        const ArchiveMaintenance::NasMoveStats result =
            ArchiveMaintenance::moveExpiredDaysToNas(localRoot, nasRoot, moveBefore, skipBefore, &m_shuttingDown);
        const qint64 elapsedSec = timer.elapsed() / 1000;
        QMetaObject::invokeMethod(this, [this, result, today, elapsedSec]() {
            m_nasRunning = false;
            const QString summary = QStringLiteral("移动 %1 个文件（%2 MB），清空 %3 个日期目录，用时 %4 秒")
                                        .arg(result.files).arg(result.bytes / 1048576.0, 0, 'f', 1)
                                        .arg(result.days).arg(elapsedSec);
            const QString time = QDateTime::currentDateTime().toString(QStringLiteral("MM-dd HH:mm"));
            if (result.stopped) {
                LOG_INFO("[NAS] 程序退出，归档暂停：{}", summary.toStdString());
            } else if (result.ok) {
                LOG_INFO("[NAS] 归档完成：{}", summary.toStdString());
                m_nasStatus = QStringLiteral("%1 归档完成：%2").arg(time, summary);
                QMutexLocker locker(&m_dbMutex);
                QSqlDatabase db = QSqlDatabase::database();
                DBSchema::setConfig(db, "nas/lastRunDate", today.toString(Qt::ISODate));
            } else {
                LOG_ERROR("[NAS] 归档未完成（{}），一小时后重试：{}", summary.toStdString(), result.error.toStdString());
                m_nasStatus = QStringLiteral("%1 归档未完成：%2（%3）").arg(time, result.error, summary);
                setStatusMessage(QStringLiteral("NAS 归档未完成：%1").arg(result.error));
            }
            if (result.files > 0) {
                SearchService::clearImageLookupCache();
                checkStorage();
            }
            emit nasArchiveChanged();
        }, Qt::QueuedConnection);
    });
    return QString();
}
