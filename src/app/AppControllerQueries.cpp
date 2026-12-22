// AppController：检测记录查询、报警操作、后台统计、热力图像与最新轮位图像、日志检索。
#include "app/AppController.h"
#include "app/AppControllerInternal.h"
#include "data/DbSchema.h"
#include "common/AppLogger.h"
#include "common/WheelIdentity.h"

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
#include "common/LogExport.h"
#include "common/AlertCsvLog.h"
#include <QStandardPaths>
#include <QUrl>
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


using AppControllerInternal::getThreadDatabase;
using AppControllerInternal::kMaxPageSize;
using AppControllerInternal::legacyFtpLogPrefix;
using SearchService::RecordFilter;
using SearchService::buildRecordFilter;
using SearchService::parseResultFilter;
using SearchService::queryRecordPage;
using SearchService::resolveRecordImage;

QStringList AppController::alertHandlers() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    return SettingsStore::loadAlertHandlers(db);
}

QString AppController::addAlertHandler(const QString &name)
{
    const QString clean = SettingsStore::normalizeAlertHandlerName(name);
    if (clean.isEmpty()) return QStringLiteral("请输入人员姓名");
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        QStringList names = SettingsStore::loadAlertHandlers(db);
        if (names.contains(clean, Qt::CaseInsensitive)) return QStringLiteral("该人员已在名单中");
        if (names.size() >= SettingsStore::kMaxAlertHandlers)
            return QStringLiteral("名单最多 %1 人").arg(SettingsStore::kMaxAlertHandlers);
        names.append(clean);
        if (!SettingsStore::saveAlertHandlers(db, names)) return QStringLiteral("保存失败，请查看日志");
    }
    LOG_INFO("添加报警处置人员：{}", clean.toStdString());
    emit alertHandlersChanged();
    return {};
}

bool AppController::removeAlertHandler(const QString &name)
{
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        QStringList names = SettingsStore::loadAlertHandlers(db);
        if (!names.removeOne(name)) return false;
        if (!SettingsStore::saveAlertHandlers(db, names)) return false;
    }
    LOG_INFO("移除报警处置人员：{}", name.toStdString());
    emit alertHandlersChanged();
    return true;
}

QVariantMap AppController::deviationThresholds() const
{
    QMutexLocker locker(&m_dbMutex);
    QSqlDatabase db = QSqlDatabase::database();
    const SettingsStore::DeviationThresholds t = SettingsStore::loadDeviationThresholds(db);
    return {{QStringLiteral("red"), t.red}, {QStringLiteral("yellow"), t.yellow}, {QStringLiteral("blue"), t.blue}};
}

bool AppController::setDeviationThresholds(double red, double yellow, double blue)
{
    if (!SettingsStore::validDeviationThresholds(red, yellow, blue)) {
        LOG_WARN("偏差矩阵阈值无效，未保存: 红色={}, 黄色={}, 蓝色={}", red, yellow, blue);
        return false;
    }
    {
        QMutexLocker locker(&m_dbMutex);
        QSqlDatabase db = QSqlDatabase::database();
        if (!SettingsStore::saveDeviationThresholds(db, red, yellow, blue)) {
            LOG_ERROR("偏差矩阵阈值保存失败: 红色={}, 黄色={}, 蓝色={}", red, yellow, blue);
            return false;
        }
    }
    LOG_INFO("偏差矩阵阈值已保存: 偏差 > {} 为红色, 偏差 < {} 为黄色, 偏差 < {} 为蓝色", red, yellow, blue);
    return true;
}

QString AppController::deviationLevel(double deviation, double red, double yellow, double blue) const
{
    return SettingsStore::deviationLevel(deviation, {red, yellow, blue});
}

// 处置入库成功后：未检出轮位写入报警处置日志，并在桌面的报警处理记录 CSV 追加本次各轮位的行。
// CSV 写入失败（如文件被 Excel 打开锁定）不影响已入库的处置状态，只在结果中提示。
static void recordAlertDisposition(QVariantMap &result, const QString &kind, const QString &start, const QString &end,
                                   int rack, int wheel, const QString &operatorName, const QList<int> &missed)
{
    const bool handled = kind == QLatin1String("handled");
    const QDateTime now = QDateTime::currentDateTime();
    const QString range = start + QStringLiteral(" 至 ") + end;
    QList<QStringList> rows;
    rows.append(AlertCsvLog::makeRow(now, rack, wheel,
                                     handled ? AlertCsvLog::Mark::Handled : AlertCsvLog::Mark::FalseAlarm,
                                     operatorName,
                                     QStringLiteral("日期 %1，更新记录 %2 条")
                                         .arg(range).arg(result.value(QStringLiteral("affected")).toLongLong())));
    QVariantList missedList;
    for (const int id : missed) {
        LOG_INFO("报警处置未检出登记，操作员={}，架号={}，轮位={}，操作=未检出（人为更换，软件未检出），日期={} 至 {}，更新记录=0",
                 operatorName.toStdString(), rack, WheelIdentity::logName(id).toStdString(),
                 start.toStdString(), end.toStdString());
        rows.append(AlertCsvLog::makeRow(now, rack, id, AlertCsvLog::Mark::Missed, operatorName,
                                         QStringLiteral("人为更换轮，软件未检出（随 %1 处置登记）")
                                             .arg(WheelIdentity::tagName(wheel))));
        missedList.append(id);
    }
    const QString path = AlertCsvLog::defaultPath();
    QString error;
    const bool csvOk = AlertCsvLog::appendRows(path, rows, error);
    if (csvOk)
        LOG_INFO("报警处理记录已追加到 {}，{} 行", QDir::toNativeSeparators(path).toStdString(), rows.size());
    else
        LOG_WARN("报警处理记录 CSV 追加失败（处置状态已入库），架号={}，轮位={}：{}",
                 rack, WheelIdentity::logName(wheel).toStdString(), error.toStdString());
    result.insert(QStringLiteral("missed"), missedList);
    result.insert(QStringLiteral("csvOk"), csvOk);
    result.insert(QStringLiteral("csvPath"), QDir::toNativeSeparators(path));
    if (!csvOk) result.insert(QStringLiteral("csvError"), error);
}

int AppController::requestAlertOperation(const QString &kind, const QString &start, const QString &end,
                                         int rack, int wheel, int page, const QString &operatorName,
                                         const QVariantList &missedWheels)
{
    const int requestId = ++m_statsRequestSeq;
    const QString archiveDir = m_archiveDirectory;
    const QString sourceDir = m_sourceDirectory;
    const QString operatorText = SettingsStore::normalizeAlertHandlerName(operatorName);
    const bool disposition = kind == QLatin1String("handled") || kind == QLatin1String("falseAlarm");
    if (disposition) {
        // 处置人可从系统设置的预设名单中选择，也可直接填写名单外的姓名；只拒绝空名
        QString error;
        if (operatorText.isEmpty())
            error = QStringLiteral("请填写处置人员");
        if (!error.isEmpty()) {
            LOG_WARN("报警处置被拒绝，架号={}，轮位={}：{}", rack, WheelIdentity::logName(wheel).toStdString(), error.toStdString());
            QMetaObject::invokeMethod(this, [this, requestId, error]() {
                emit alertOperationFinished(requestId, {{QStringLiteral("ok"), false},
                                                        {QStringLiteral("error"), error}});
            }, Qt::QueuedConnection);
            return requestId;
        }
    }
    // 只有"已处理"可附带软件未检出的轮位；去重并排除本次处置的轮位
    QList<int> missed;
    if (kind == QLatin1String("handled")) {
        for (const QVariant &value : missedWheels) {
            const int id = WheelIdentity::validId(value);
            if (id > 0 && id != wheel && !missed.contains(id)) missed.append(id);
        }
        std::sort(missed.begin(), missed.end());
    }
    (void)QtConcurrent::run(&m_statsPool, [this, requestId, kind, start, end, rack, wheel, page, archiveDir, sourceDir,
                                           operatorText, disposition, missed]() {
        QVariantMap result = SearchService::alertOperation(getThreadDatabase(), kind, start, end,
                                                           rack, wheel, page, archiveDir, sourceDir,
                                                           operatorText);
        if (disposition && result.value(QStringLiteral("ok")).toBool())
            recordAlertDisposition(result, kind, start, end, rack, wheel, operatorText, missed);
        QMetaObject::invokeMethod(this, [this, requestId, result]() {
            emit alertOperationFinished(requestId, result);
        }, Qt::QueuedConnection);
    });
    return requestId;
}

int AppController::currentRackHint() const
{
    return m_currentCarrierId >= 1 && m_currentCarrierId <= 50 ? m_currentCarrierId : 0;
}

int AppController::requestStats(const QString &kind, const QVariantList &args)
{
    const int requestId = ++m_statsRequestSeq;
    // 首页概览依赖主线程状态，在投递前取出
    const QVariantList effectiveArgs = kind == QLatin1String("homepageCurrentDetection")
        ? QVariantList{currentRackHint()} : args;

    (void)QtConcurrent::run(&m_statsPool, [this, requestId, kind, effectiveArgs]() {
        bool known = false;
        const QVariant result = StatsService::run(getThreadDatabase(), kind, effectiveArgs, &known);
        if (!known) LOG_WARN("未知统计请求或参数不足: {}", kind.toStdString());
        QMetaObject::invokeMethod(this, [this, requestId, kind, result]() {
            emit statsReady(requestId, kind, result);
        }, Qt::QueuedConnection);
    });
    return requestId;
}

int AppController::requestLatestWheelImage(int rackNumber, int wheelNumber)
{
    const int requestId = ++m_latestWheelImageSeq;
    const QString archiveDir = m_archiveDirectory;
    const QString sourceDir = m_sourceDirectory;
    // 查库并在磁盘上定位图片，库大、图片目录大时耗时明显，放到查询线程执行
    (void)QtConcurrent::run(&m_searchPool, [this, requestId, rackNumber, wheelNumber, archiveDir, sourceDir]() {
        const QVariantMap image = SearchService::latestWheelImage(getThreadDatabase(), rackNumber, wheelNumber,
                                                                  archiveDir, sourceDir);
        QMetaObject::invokeMethod(this, [this, requestId, image]() {
            emit latestWheelImageReady(requestId, image);
        }, Qt::QueuedConnection);
    });
    return requestId;
}

int AppController::requestRoundImages()
{
    const int requestId = ++m_roundImagesRequestSeq;
    const QString archiveDir = m_archiveDirectory;
    const QString sourceDir = m_sourceDirectory;
    (void)QtConcurrent::run(&m_searchPool, [this, requestId, archiveDir, sourceDir]() {
        QElapsedTimer timer;
        timer.start();
        const QVariantList racks = SearchService::latestRoundImages(getThreadDatabase(), archiveDir, sourceDir);
        int rackCount = 0;
        int imageCount = 0;
        int missingCount = 0;
        for (const QVariant &value : racks) {
            const QVariantMap rack = value.toMap();
            const int cameras = rack.value(QStringLiteral("cameraCount")).toInt();
            const int images = rack.value(QStringLiteral("imageCount")).toInt();
            if (cameras > 0) ++rackCount;
            imageCount += images;
            missingCount += cameras - images;
        }
        LOG_INFO("热力图像：本轮汇总完成，有记录的架={}，可显示图像={}，有记录缺图像={}，耗时={}ms",
                 rackCount, imageCount, missingCount, timer.elapsed());
        QMetaObject::invokeMethod(this, [this, requestId, racks]() {
            emit roundImagesReady(requestId, racks);
        }, Qt::QueuedConnection);
    });
    return requestId;
}

int AppController::cachedCount(CountCache &cache, const QString &key, int page)
{
    QMutexLocker locker(&m_countCacheMutex);
    return page > 1 && cache.key == key ? cache.total : -1;
}

void AppController::storeCount(CountCache &cache, const QString &key, int total)
{
    QMutexLocker locker(&m_countCacheMutex);
    cache.key = key;
    cache.total = total;
}

void AppController::searchPaged(const QString &startText, const QString &endText, const QString &serialKeyword, int rackNumber, const QString &wheelNo, const QString &resultFilter, int page, int pageSize)
{
    if (page < 1) page = 1;
    pageSize = qBound(1, pageSize <= 0 ? 10 : pageSize, kMaxPageSize);

    const int gen = ++m_searchGeneration;
    const QString archiveDir = m_archiveDirectory;
    const QString sourceDir = m_sourceDirectory;

    (void)QtConcurrent::run(&m_searchPool, [this, gen, startText, endText, serialKeyword, rackNumber, wheelNo, resultFilter, page, pageSize, archiveDir, sourceDir]() {
        RecordFilter filter = buildRecordFilter(startText, endText, rackNumber, wheelNo);
        const QString serialToken = serialKeyword.trimmed();
        if (!serialToken.isEmpty()) {
            filter.addDetailOnly(QStringLiteral("imagename LIKE :filename"), QStringLiteral(":filename"),
                                 serialToken.contains('%') ? serialToken : QStringLiteral("%") + serialToken + QStringLiteral("%"));
        }
        int parsedResult = 0;
        if (parseResultFilter(resultFilter, parsedResult))
            filter.addDimension(QStringLiteral("result = :res"), QStringLiteral(":res"), parsedResult);

        QSqlDatabase db = getThreadDatabase();
        if (!db.isValid() || !db.isOpen()) {
            LOG_ERROR("分页搜索失败，后台数据库无法打开");
            return;
        }

        QElapsedTimer total;
        total.start();
        QReadLocker gate(&m_queryGate); // 后台缓存预热进行中时等它结束
        const QString countKey = filter.cacheKey(QStringLiteral("record"));
        const int knownTotal = cachedCount(m_recordCountCache, countKey, page);
        int totalCount = 0;
        QVector<ImageItem> items;
        SearchService::PageTiming timing;
        if (!queryRecordPage(db, QStringLiteral("record"), filter, page, pageSize, archiveDir, sourceDir, totalCount, items,
                             knownTotal, &timing))
            return;
        if (timing.counted) storeCount(m_recordCountCache, countKey, totalCount);
        LOG_INFO("数据查询第 {} 页: 总数 {} 条（{}），统计 {} ms，数据 {} ms，图片查找 {} ms，合计 {} ms；"
                 "范围 {} 至 {}，架号={}，轮位={}，图片名='{}'",
                 page, totalCount, !timing.counted ? "沿用" : timing.summarized ? "按日汇总" : "COUNT",
                 timing.countMs, timing.dataMs, timing.resolveMs,
                 total.elapsed(), startText.toStdString(), endText.toStdString(), rackNumber, wheelNo.toStdString(),
                 serialToken.toStdString());
        // 图片目录丢失时整页都缺图：每次查询只汇总一条，避免逐行告警刷屏并反复触发状态栏刷新
        QStringList missing;
        for (const ImageItem &item : std::as_const(items)) {
            if (item.filePath.isEmpty()) missing << item.fileName;
        }
        if (!missing.isEmpty()) {
            LOG_WARN("分页搜索第 {} 页有 {}/{} 张图片文件缺失（图像目录: {}），例如: {}",
                     page, missing.size(), items.size(), archiveDir.toStdString(),
                     missing.mid(0, 3).join(QStringLiteral(", ")).toStdString());
        }

        LOG_DEBUG("searchPaged: start={} end={} serial={} rack={} wheel={} res={} page={} pageSize={} count={}",
                  startText.toStdString(), endText.toStdString(), serialToken.toStdString(),
                  rackNumber, wheelNo.toStdString(), resultFilter.toStdString(), page, pageSize, totalCount);

        if (m_searchGeneration.load() != gen) return;
        QMetaObject::invokeMethod(this, [this, gen, items, totalCount]() {
            if (m_searchGeneration.load() != gen) return;
            m_searchImagesModel.clear();
            m_searchImagesModel.setItems(items);
            m_searchSummary = QStringLiteral("取得 %1 条记录").arg(totalCount);
            emit searchSummaryChanged();
            emit searchPagedResult(totalCount);
        }, Qt::QueuedConnection);
    });
}

void AppController::alertSearchPaged(const QString &startText, const QString &endText,
                                     int rackNumber, const QString &wheelNo,
                                     int page, int pageSize)
{
    if (page < 1) page = 1;
    pageSize = qBound(1, pageSize <= 0 ? 10 : pageSize, kMaxPageSize);

    const int gen = ++m_alertSearchGeneration;
    const QString archiveDir = m_archiveDirectory;
    const QString sourceDir = m_sourceDirectory;

    (void)QtConcurrent::run(&m_searchPool, [this, gen, startText, endText, rackNumber, wheelNo, page, pageSize, archiveDir, sourceDir]() {
        const RecordFilter filter = buildRecordFilter(startText, endText, rackNumber, wheelNo);

        QSqlDatabase db = getThreadDatabase();
        if (!db.isValid() || !db.isOpen()) return;

        QElapsedTimer total;
        total.start();
        QReadLocker gate(&m_queryGate); // 后台缓存预热进行中时等它结束
        const QString countKey = filter.cacheKey(QStringLiteral("alertrecord"));
        const int knownTotal = cachedCount(m_alertCountCache, countKey, page);
        int totalCount = 0;
        QVector<ImageItem> items;
        SearchService::PageTiming timing;
        if (!queryRecordPage(db, QStringLiteral("alertrecord"), filter, page, pageSize, archiveDir, sourceDir, totalCount, items,
                             knownTotal, &timing))
            return;
        if (timing.counted) storeCount(m_alertCountCache, countKey, totalCount);
        LOG_INFO("报警查询第 {} 页: 总数 {} 条（{}），统计 {} ms，数据 {} ms，图片查找 {} ms，合计 {} ms；"
                 "范围 {} 至 {}，架号={}，轮位={}",
                 page, totalCount, timing.counted ? "COUNT" : "沿用", timing.countMs, timing.dataMs, timing.resolveMs,
                 total.elapsed(), startText.toStdString(), endText.toStdString(), rackNumber, wheelNo.toStdString());

        if (m_alertSearchGeneration.load() != gen) return;
        QMetaObject::invokeMethod(this, [this, gen, items, totalCount]() {
            if (m_alertSearchGeneration.load() != gen) return;
            m_searchImagesModel.clear();
            m_searchImagesModel.setItems(items);
            m_searchSummary = QStringLiteral("取得 %1 条报警记录").arg(totalCount);
            emit searchSummaryChanged();
            emit searchPagedResult(totalCount);
        }, Qt::QueuedConnection);
    });
}

void AppController::clearSearch()
{
    m_searchImagesModel.clear();
    m_searchSummary = QStringLiteral("(debug) search cleared");
    emit searchSummaryChanged();
}

QVariantList AppController::gearSumResult() const {
    return m_gearSumResult;
}

void AppController::gearSumQuery(const QString &startDate, const QString &endDate, const QString &rackno, const QVariant &selectedTurns) {
    // 按日期范围对全部架号分组统计，在统计线程执行；只采用最后一次请求的结果
    const int generation = ++m_gearSumGeneration;
    const QVariantList turns = selectedTurns.isValid() ? selectedTurns.toList() : QVariantList();
    (void)QtConcurrent::run(&m_statsPool, [this, generation, startDate, endDate, rackno, turns]() {
        const QVariantList out = StatsService::gearSum(getThreadDatabase(), startDate, endDate, rackno, turns);
        QMetaObject::invokeMethod(this, [this, generation, out]() {
            if (generation != m_gearSumGeneration) return;
            m_gearSumResult = out;
            LOG_DEBUG("gearSum 汇总统计计算完成，已触发更新");
            emit gearSumResultChanged();
        }, Qt::QueuedConnection);
    });
}

int AppController::requestLogs(const QString &startDate, const QString &endDate, const QString &level, const QString &keyword,
                               int page, int pageSize, const QString &category)
{
    m_logRequest = {startDate,endDate,level,keyword,page,pageSize,category};
    ++m_logGeneration;
    if (!m_logBusy) startLogQuery();
    return m_logGeneration;
}

void AppController::startLogQuery()
{
    m_logBusy = true;
    const auto request = m_logRequest;
    m_activeLogRequest = m_logGeneration;
    m_logWatcher.setFuture(QtConcurrent::run(&m_logPool, [request]() {
        auto result = AppLogger::queryLogRange(request[0].toString(), request[1].toString(), request[2].toString(),
                                               request[3].toString(), request[4].toInt(), request[5].toInt(),
                                               request[6].toString());
        result["stats"] = AppLogger::getLogStats();
        return result;
    }));
}

QString AppController::logExportFolderUrl() const
{
    QString dir = m_lastLogExportDir;
    if (dir.isEmpty() || !QFileInfo(dir).isDir())
        dir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (dir.isEmpty() || !QFileInfo(dir).isDir())
        dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
    return dir.isEmpty() ? QString() : QUrl::fromLocalFile(dir).toString();
}

int AppController::exportLogs(const QString &startDate, const QString &endDate, const QString &level,
                              const QString &keyword, const QString &category, const QString &format,
                              const QString &target)
{
    const int requestId = ++m_logExportSeq;
    const QString targetPath = ImageExport::localPathFromSource(target);
    const bool xlsx = format.compare(QLatin1String("xlsx"), Qt::CaseInsensitive) == 0;
    // 跨多天的日志可能有数十 MB，读取与写文件都放到后台线程
    (void)QtConcurrent::run(&m_exportPool, [this, requestId, startDate, endDate, level, keyword, category, xlsx, targetPath]() {
        QElapsedTimer timer;
        timer.start();
        const bool alertDisposition = category.trimmed() == QLatin1String("alertDisposition");
        LogExport::Table table = LogExport::makeTable(alertDisposition);
        QString error;
        bool ok = AppLogger::forEachLog(startDate, endDate, level, keyword, category,
            [&](const QString &time, const QString &lvl, const QString &message, const QString &) {
                LogExport::appendLogRow(table, alertDisposition, time, lvl, message);
                return !xlsx || table.rows.size() <= LogExport::kMaxXlsxRows;
            }, &error);
        // 文件按时间正序写出，与日志文件一致
        QByteArray data;
        if (ok) {
            data = xlsx ? LogExport::toXlsx(table, alertDisposition ? QStringLiteral("报警处置") : QStringLiteral("日志"), &error)
                        : LogExport::toCsv(table);
            ok = !data.isEmpty() && LogExport::writeFile(targetPath, data, error);
        }
        const qint64 rows = table.rows.size();
        QString message;
        if (ok) {
            message = QStringLiteral("已导出 %1 条日志").arg(rows);
            LOG_INFO("日志导出完成: 格式={}, 类型={}, 日期={} 至 {}, 条数={}, 文件={}, 耗时={}ms",
                     xlsx ? "xlsx" : "csv", category.toStdString(), startDate.toStdString(), endDate.toStdString(),
                     rows, targetPath.toStdString(), timer.elapsed());
        } else {
            message = QStringLiteral("导出失败：%1").arg(error.isEmpty() ? QStringLiteral("未知原因") : error);
            LOG_WARN("日志导出失败: 文件={}, 原因={}", targetPath.toStdString(), error.toStdString());
        }
        QMetaObject::invokeMethod(this, [this, requestId, ok, message, targetPath]() {
            if (ok) m_lastLogExportDir = QFileInfo(targetPath).absolutePath();
            emit logExportFinished(requestId, ok, message, ok ? targetPath : QString());
        }, Qt::QueuedConnection);
    });
    return requestId;
}

void AppController::openLogDirectory()
{
    const QString dirPath = AppLogger::getLogDirectory();
    QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
    LOG_INFO("在系统管理器中打开日志目录: {}", dirPath.toStdString());
}

QString AppController::alertCsvFileName() const
{
    return AlertCsvLog::fileName();
}
