#pragma once

#include "app/BatchTypes.h"
#include "app/ImageListModel.h"
#include "network/FtpIngestService.h"
#include "network/TcpDataReceiver.h"
#include "ingest/IngestCoordinator.h"
#include "common/StorageMonitor.h"
#include "common/WheelIdentity.h"

#include <QFile>
#include <QObject>
#include <QHash>
#include <QDateTime>
#include <QSet>
#include <QUrl>
#include <QVariantList>
#include <QVector>
#include <QMutex>
#include <QReadWriteLock>
#include <QTimer>
#include <memory>
#include <atomic>
#include <QThreadPool>
#include <QThread>
#include <QFutureWatcher>

class AppController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString sourceDirectory READ sourceDirectory NOTIFY sourceDirectoryChanged)
    Q_PROPERTY(QString archiveDirectory READ archiveDirectory NOTIFY archiveDirectoryChanged)
    Q_PROPERTY(QString imagesDirectory READ archiveDirectory NOTIFY archiveDirectoryChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // NAS 归档：最近一次运行结果与是否正在运行
    Q_PROPERTY(QString nasArchiveStatus READ nasArchiveStatus NOTIFY nasArchiveChanged)
    Q_PROPERTY(bool nasArchiveRunning READ nasArchiveRunning NOTIFY nasArchiveChanged)
    Q_PROPERTY(QString currentSerialsRaw READ currentSerialsRaw NOTIFY currentBatchChanged)
    Q_PROPERTY(QString alertCsvFileName READ alertCsvFileName CONSTANT)
    Q_PROPERTY(QString currentReceivedAtText READ currentReceivedAtText NOTIFY currentBatchChanged)
    Q_PROPERTY(int currentRoundNumber READ currentRoundNumber NOTIFY currentBatchChanged)
    Q_PROPERTY(int currentCopiedCount READ currentCopiedCount NOTIFY currentBatchChanged)
    Q_PROPERTY(int currentExpectedCount READ currentExpectedCount NOTIFY currentBatchChanged)
    Q_PROPERTY(QString searchSummary READ searchSummary NOTIFY searchSummaryChanged)
    Q_PROPERTY(QString defaultSearchStart READ defaultSearchStart NOTIFY defaultSearchRangeChanged)
    Q_PROPERTY(QString defaultSearchEnd READ defaultSearchEnd NOTIFY defaultSearchRangeChanged)
    Q_PROPERTY(QString homepageDescription READ homepageDescription NOTIFY homepageDescriptionChanged)
    // 首页三维装配体模型，随程序分发在 assets/models/ 目录，运行时按文件加载（不编进资源）
    Q_PROPERTY(QUrl homeModelUrl READ homeModelUrl CONSTANT)
    Q_PROPERTY(bool isDark READ isDarkMode WRITE setDarkMode NOTIFY darkModeChanged)
    Q_PROPERTY(ImageListModel *currentImagesModel READ currentImagesModel CONSTANT)
    Q_PROPERTY(ImageListModel *searchImagesModel READ searchImagesModel CONSTANT)
    Q_PROPERTY(bool tcpRunning READ tcpRunning NOTIFY tcpServerStateChanged)
    Q_PROPERTY(int tcpPort READ tcpPort WRITE setTcpPort NOTIFY tcpServerStateChanged)
    Q_PROPERTY(int tcpClientCount READ tcpClientCount NOTIFY tcpServerStateChanged)
    Q_PROPERTY(QString ftpUser READ ftpUser NOTIFY ftpSettingsChanged)
    Q_PROPERTY(QString ftpRoot READ ftpRoot NOTIFY ftpSettingsChanged)
    Q_PROPERTY(int ftpPort READ ftpPort NOTIFY ftpSettingsChanged)
    Q_PROPERTY(bool ftpRunning READ ftpRunning NOTIFY ftpServerStateChanged)
    Q_PROPERTY(int ftpClientCount READ ftpClientCount NOTIFY ftpServerStateChanged)
    Q_PROPERTY(QVariantList ftpAccounts READ ftpAccounts NOTIFY ftpSettingsChanged)
    Q_PROPERTY(QStringList alertHandlers READ alertHandlers NOTIFY alertHandlersChanged)
    Q_PROPERTY(QVariantList slotMapping READ slotMapping NOTIFY mappingChanged)
    Q_PROPERTY(QVariantList gearSumResult READ gearSumResult NOTIFY gearSumResultChanged)
    Q_PROPERTY(QVariantMap latestWarnOrError READ latestWarnOrError NOTIFY latestWarnOrErrorChanged)
    // {level: ok|warn|rejectUploads|rejectData, path, freeBytes, totalBytes, freePercent}
    Q_PROPERTY(QVariantMap storageStatus READ storageStatus NOTIFY storageStatusChanged)

public:
    explicit AppController(QObject *parent = nullptr);
    ~AppController() override;

    QString sourceDirectory() const;
    QString archiveDirectory() const;
    QString statusMessage() const;
    QString currentSerialsRaw() const;
    QString currentReceivedAtText() const;
    int currentRoundNumber() const;
    int currentCopiedCount() const;
    int currentExpectedCount() const;
    QString searchSummary() const;
    QString defaultSearchStart() const;
    QString defaultSearchEnd() const;
    QString homepageDescription() const;
    QUrl homeModelUrl() const;
    ImageListModel *currentImagesModel();
    ImageListModel *searchImagesModel();

    // wheelId 就是轮位（1～8 走行轮，9～16 驱动轮）；以下接口统一按轮位取名称与类别。
    Q_INVOKABLE int wheelPosition(const QVariant &raw) const { return WheelIdentity::position(raw); }
    Q_INVOKABLE int wheelRawId(const QVariant &position) const { return WheelIdentity::rawId(position); }
    Q_INVOKABLE int wheelTypeIndex(const QVariant &raw) const { return WheelIdentity::typeIndex(raw); }
    Q_INVOKABLE QString wheelTypeName(const QVariant &raw) const { return WheelIdentity::typeName(raw); }
    Q_INVOKABLE QString wheelTagName(const QVariant &raw) const { return WheelIdentity::tagName(raw); }
    Q_INVOKABLE int wheelFromTagName(const QString &name) const { return WheelIdentity::rawForTag(name); }
    Q_INVOKABLE QString wheelLabel(const QVariant &raw) const { return WheelIdentity::label(raw); }
    // 报警处理记录 CSV 的文件名（位于当前用户桌面）
    QString alertCsvFileName() const;
    Q_INVOKABLE QString wheelCsvIdentity(const QVariant &raw) const { return WheelIdentity::csvIdentity(raw); }

    // 所有查询/跨页跳转参数始终是轮位，0 表示不筛选轮位。
    Q_INVOKABLE void searchPaged(const QString &startText, const QString &endText, const QString &serialKeyword, int rackNumber, const QString &wheelNo, const QString &resultFilter, int page, int pageSize);
    Q_INVOKABLE void alertSearchPaged(const QString &startText, const QString &endText,
                                      int rackNumber, const QString &wheelNo,
                                      int page, int pageSize);
    Q_INVOKABLE void clearSearch();
    Q_INVOKABLE void startFtpServer();
    Q_INVOKABLE void stopFtpServer();
    Q_INVOKABLE void startTcpServer();
    Q_INVOKABLE void stopTcpServer();
    Q_INVOKABLE void setTcpPort(int port);
    Q_INVOKABLE bool tcpRunning() const;
    Q_INVOKABLE int tcpPort() const;
    Q_INVOKABLE int tcpClientCount() const;
    // 上次异常退出后在维护线程中做一次完整性检查（启动时不再同步检查整个库）；不通过时标记，提示重启后恢复
    void scheduleIntegrityCheck();
    Q_SLOT void onFtpImageStored(const QString &filePath, const QString &requestedPath);
    Q_INVOKABLE QString ftpUser() const;
    Q_INVOKABLE QString ftpRoot() const;
    Q_INVOKABLE int ftpPort() const;
    Q_INVOKABLE bool ftpRunning() const;
    Q_INVOKABLE int ftpClientCount() const;
    Q_INVOKABLE void setFtpRoot(const QString &root);
    Q_INVOKABLE void setFtpPort(int port);
    Q_INVOKABLE QVariantList ftpAccounts() const;
    Q_INVOKABLE void addFtpAccount(const QString &user, const QString &pass);
    Q_INVOKABLE void removeFtpAccount(const QString &user);
    Q_INVOKABLE QVariantList slotMapping() const;
    Q_INVOKABLE void setSlotMapping(int sourceOneBased, int targetValue);
    // 报警操作在后台线程执行，结果通过请求编号返回，页面丢弃过期响应。
    // 处置操作（handled / falseAlarm）必须提供系统设置中预设的处置人员姓名，写入处置日志。
    // handled 时 missedWheels 为人工换轮时发现的、软件未检出的同架其他轮位（1..16），逐个记为"未检出"。
    // 处置成功后在当前用户桌面的报警处理记录 CSV 中追加行（结果中 csvOk / csvError / csvPath）。
    Q_INVOKABLE int requestAlertOperation(const QString &kind, const QString &start, const QString &end,
                                          int rack, int wheel, int page = 1,
                                          const QString &operatorName = QString(),
                                          const QVariantList &missedWheels = {});
    Q_SIGNAL void alertOperationFinished(int requestId, const QVariantMap &result);
    // 报警处置人员名单（系统设置中维护）。add 返回空串表示成功，否则为失败原因。
    QStringList alertHandlers() const;
    Q_INVOKABLE QString addAlertHandler(const QString &name);
    Q_INVOKABLE bool removeAlertHandler(const QString &name);
    // 偏差矩阵着色阈值 {red, yellow, blue}；set 在 red > 0 且 blue < yellow < red 时保存并返回 true
    Q_INVOKABLE QVariantMap deviationThresholds() const;
    Q_INVOKABLE bool setDeviationThresholds(double red, double yellow, double blue);
    // 单元格着色等级 red / yellow / blue / normal / none，规则见 SettingsStore::deviationLevel
    Q_INVOKABLE QString deviationLevel(double deviation, double red, double yellow, double blue) const;
    // 异步统计：kind 与参数见 StatsService::run；结果经 statsReady 返回。
    Q_INVOKABLE int requestStats(const QString &kind, const QVariantList &args = {});
    // 某架号某轮位最新一张检测图像，后台查询，结果经 latestWheelImageReady 返回（无记录时为空 map）
    Q_INVOKABLE int requestLatestWheelImage(int rackNumber, int wheelNumber);
    // 热力图像：后台查询 50 架最近一轮的 12 相机图像，结果经 roundImagesReady 返回
    Q_INVOKABLE int requestRoundImages();
    Q_INVOKABLE QVariantList weeklyReports();
    Q_INVOKABLE void openReportFile(const QString &fileName);
    Q_INVOKABLE void gearSumQuery(const QString &startDate, const QString &endDate, const QString &rackno, const QVariant &selectedTurns);
    Q_INVOKABLE bool saveCsv(const QString &filePath, const QString &content);
    Q_INVOKABLE void triggerCleanup();
    Q_INVOKABLE int cleanupKeepDays() const;
    Q_INVOKABLE int cleanupLogKeepDays() const;
    Q_INVOKABLE int cleanupRunHour() const;
    Q_INVOKABLE void setCleanupKeepDays(int days);
    Q_INVOKABLE void setCleanupLogKeepDays(int days);
    Q_INVOKABLE void setCleanupRunHour(int hour);
    // 过期记录删除前是否归档为按月 CSV（data/archive），默认开启
    Q_INVOKABLE bool cleanupArchiveCsv() const;
    Q_INVOKABLE void setCleanupArchiveCsv(bool enabled);
    Q_INVOKABLE void openCsvArchiveDirectory();
    // NAS 归档：图片先存本地，超过本地保留天数的日期目录（images/yyyy-MM-dd）每天移到 NAS 归档目录。
    // 设置函数返回错误说明，成功返回空串
    Q_INVOKABLE bool nasArchiveEnabled() const;
    Q_INVOKABLE QString setNasArchiveEnabled(bool enabled);
    Q_INVOKABLE QString nasArchiveDirectory() const;
    Q_INVOKABLE QString setNasArchiveDirectory(const QString &path);
    Q_INVOKABLE int nasKeepLocalDays() const;
    Q_INVOKABLE void setNasKeepLocalDays(int days);
    Q_INVOKABLE QString triggerNasArchive();
    Q_INVOKABLE void openNasArchiveDirectory();
    QString nasArchiveStatus() const { return m_nasStatus; }
    bool nasArchiveRunning() const { return m_nasRunning; }
    Q_INVOKABLE bool saveHomepageDescription(const QString &description);
    Q_INVOKABLE bool isDarkMode() const;
    Q_INVOKABLE void setDarkMode(bool dark);
    Q_INVOKABLE bool verifySettingsPassword(const QString &password) const;
    Q_INVOKABLE bool changeSettingsPassword(const QString &currentPassword,
                                            const QString &newPassword);
    Q_INVOKABLE bool resetSettingsPassword();
    // 命令面板等未授权入口使用：需当前设置密码或维护口令
    Q_INVOKABLE bool resetSettingsPasswordAuthorized(const QString &password);
    Q_INVOKABLE bool hasMaintenancePassword() const;
    Q_INVOKABLE bool setMaintenancePassword(const QString &currentSettingsPassword, const QString &newPassword);
    Q_INVOKABLE void activateEnglishInputMethod();

    // 日志检索在后台线程执行，结果经 logQueryFinished 返回（附带今日统计 stats）。
    // startDate ~ endDate 含两端，最多 AppLogger::kMaxLogQueryDays 天；category 为 "all" 或 "alertDisposition"
    Q_INVOKABLE int requestLogs(const QString &startDate, const QString &endDate, const QString &level,
                                const QString &keyword, int page, int pageSize, const QString &category = QString());
    // 按当前日志查询条件导出全部匹配记录（不只是当前页）；format 为 "csv" 或 "xlsx"，
    // 在后台线程写文件，完成后发出 logExportFinished
    Q_INVOKABLE int exportLogs(const QString &startDate, const QString &endDate, const QString &level,
                               const QString &keyword, const QString &category, const QString &format,
                               const QString &target);
    Q_INVOKABLE QString logExportFolderUrl() const;
    Q_INVOKABLE void openLogDirectory();
    Q_INVOKABLE void copyToClipboard(const QString &text);

    // 槽位映射与目录管理接口
    Q_INVOKABLE void resetSlotMapping();
    Q_INVOKABLE void openArchiveDirectory();
    Q_INVOKABLE void openFtpRootDirectory();

    // 图像放大窗口“另存为”：保存在后台线程执行，完成后发出 imageSaveFinished
    Q_INVOKABLE QVariantMap imageFileInfo(const QString &source) const;
    Q_INVOKABLE QStringList imageSaveSuffixes(const QString &source) const;
    Q_INVOKABLE QString imageSaveFolderUrl() const;
    Q_INVOKABLE int saveImageAs(const QString &source, const QString &target);
    Q_INVOKABLE void revealFileInFolder(const QString &path);

    QVariantList gearSumResult() const;

    QVariantMap latestWarnOrError() const;
    QVariantMap storageStatus() const;
    Q_INVOKABLE void clearLatestWarnOrError();

signals:
    void logQueryFinished(int requestId, const QVariantMap &result);
    void statsReady(int requestId, const QString &kind, const QVariant &result);
    void latestWarnOrErrorChanged();
    void storageStatusChanged();
    void nasArchiveChanged();
    void alertHandlersChanged();
    void sourceDirectoryChanged();
    void archiveDirectoryChanged();
    void statusMessageChanged();
    void currentBatchChanged();
    void searchSummaryChanged();
    void defaultSearchRangeChanged();
    void homepageDescriptionChanged();
    void darkModeChanged(bool isDark);
    void ftpSettingsChanged();
    void ftpServerStateChanged();
    void tcpServerStateChanged();
    void mappingChanged();
    void gearSumResultChanged();
    void genericSearchRequested(const QString &startDate, const QString &endDate, int wheelNumber, const QString &resultType);
    void searchPagedResult(int totalCount);
    void slotUpdated(int index);
    void rackWheelMonitorUpdated();
    void roundImagesReady(int requestId, const QVariantList &racks);
    void latestWheelImageReady(int requestId, const QVariantMap &image);
    // 新的检测记录入库，或已入库记录关联到了图片
    void recordImagesChanged();
    void imageSaveFinished(int requestId, bool ok, const QString &message, const QString &targetPath);
    void logExportFinished(int requestId, bool ok, const QString &message, const QString &targetPath);

private:
    void startLogQuery();
    int currentRackHint() const;
    void loadSettings();
    void ensureDirectories();
    void loadFtpSettingsFromFile();
    bool saveFtpSettingsToFile();
    bool applyFtpConfiguration(const QString &root, int port);
    bool ftpListen(int port, const QString &root);
    QList<NetworkAccess::Subnet> networkAllowList() const;
    void ftpStop();
    void ftpPushUsers();
    void ftpPushRoot();
    void setStatusMessage(const QString &message);
    void runScheduledTasks();
    // 每日清理、NAS 归档、数据库检查与备份（已到 runHour 且不在启动推迟期内时由 runScheduledTasks 调用）
    void runDailyMaintenance(const QDateTime &now, const QString &today, const QString &lastCleanup,
                             const QString &lastBackup, const QString &lastQuickCheck,
                             bool nasEnabled, const QString &lastNas);
    void startMaintenance(bool emergency);
    QString startNasArchive(bool manual);
    void checkStorage();
    QStringList storagePaths() const;
    void submitTcpBatch(const QJsonObject &batchData, TcpDataReceiver::BatchDone done);
    void finishTcpBatch(const ImageIngest::BatchData &batch, const QStringList &consumed, QVector<ImageItem> cards,
                        bool ok, const QString &error, const TcpDataReceiver::BatchDone &done);
    void finishImageLink(const QString &requestedName, const QString &absolutePath, int linkedRows, const QString &linkError);
    void flushImageIngestLog();

    QString m_sourceDirectory;
    QString m_archiveDirectory;
    QString m_statusMessage;

    int m_currentCarrierId = 0;
    QString m_currentSerialsRaw;
    QString m_currentReceivedAtText;
    int m_currentRoundNumber = 0;
    int m_currentCopiedCount = 0;
    int m_currentExpectedCount = 12;

    QString m_searchSummary;
    QString m_defaultSearchStart;
    QString m_defaultSearchEnd;

    QString m_ftpUser;
    QString m_ftpPass;
    int m_ftpPort = 21;
    // 图像存储目录配置原值（FTP 上传与归档共用同一目录）；相对路径相对程序目录
    QString m_imageDirSetting = QStringLiteral("images");

    QMap<QString, QString> m_ftpUsers;
    bool m_ftpAllowAnonymous = false;

    QVector<int> m_slotMapping;

    // FTP 服务运行在 m_ftpThread 中，只能经 invokeMethod 访问；运行状态在主线程缓存
    QThread m_ftpThread;
    FtpIngestService *m_ftpService = nullptr;
    bool m_ftpRunning = false;
    int m_ftpClientCount = 0;
    TcpDataReceiver m_tcpReceiver;
    int m_tcpPort = 9000;


    ImageListModel m_currentImagesModel;
    ImageListModel m_searchImagesModel;
    IngestCoordinator::PendingImageCache m_pendingImages;
    QTimer m_imageIngestLogTimer;
    quint64 m_loggedImageCount = 0;
    quint64 m_loggedLinkedRows = 0;
    quint64 m_loggedCachedImages = 0;
    QVariantList m_gearSumResult;
    mutable QMutex m_dbMutex;
    QThreadPool m_logPool;
    QThreadPool m_searchPool;
    QThreadPool m_statsPool;
    int m_statsRequestSeq = 0;
    int m_roundImagesRequestSeq = 0;
    int m_latestWheelImageSeq = 0;
    int m_gearSumGeneration = 0;
    QThreadPool m_maintenancePool;
    QThreadPool m_exportPool;
    // 检测数据写库（批次入库、图片路径回填）：单线程保证按到达顺序执行
    QThreadPool m_writePool;
    int m_imageSaveSeq = 0;
    QString m_lastImageSaveDir;
    int m_logExportSeq = 0;
    QString m_lastLogExportDir;
    bool m_cleanupRunning = false;
    // NAS 归档在独立线程执行：网络存储慢，一次可能运行数小时，不能占用维护线程（备份、清理）
    QThreadPool m_nasPool;
    bool m_nasRunning = false;
    QString m_nasStatus;
    QDateTime m_lastNasAttempt;
    QTimer m_storageTimer;
    StorageMonitor::Level m_storageLevel = StorageMonitor::Level::Ok;
    QVariantMap m_storageStatus;
    QDateTime m_lastEmergencyCleanup;
    QFutureWatcher<QVariantMap> m_logWatcher;
    QVariantList m_logRequest;
    int m_logGeneration = 0;
    int m_activeLogRequest = 0;
    bool m_logBusy = false;
    QTimer m_scheduleTimer;
    bool m_reportRunning = false;
    bool m_backupRunning = false;
    QTimer m_serviceRetryTimer;
    bool m_ftpStoppedByUser = false;
    bool m_tcpStoppedByUser = false;
    QTimer m_warnNotifyTimer;
    std::atomic_bool m_warnNotifyPending{false};
    std::atomic_bool m_shuttingDown{false}; // 退出时通知维护线程中的长任务（图片路径迁移）在批次之间停止
    std::atomic<int> m_searchGeneration{0};
    std::atomic<int> m_alertSearchGeneration{0};
    // 分页查询的总数缓存：同一过滤条件翻页时沿用第一页的 COUNT（大范围、按图片名模糊查询时 COUNT 要数秒）。
    // 过滤条件变化或回到第 1 页（重新查询）时重新统计。在查询线程读写，受 m_countCacheMutex 保护
    struct CountCache { QString key; int total = -1; };
    QMutex m_countCacheMutex;
    CountCache m_recordCountCache;
    CountCache m_alertCountCache;
    int cachedCount(CountCache &cache, const QString &key, int page);
    void storeCount(CountCache &cache, const QString &key, int total);
    // 查询缓存预热（见 warmQueryCache）：独立的单线程池；m_queryGate 让预热与用户分页查询互斥
    // （用户查询取读锁，可并行；预热只在没有用户查询时取写锁）
    QThreadPool m_warmPool;
    QTimer m_warmTimer;
    std::atomic_bool m_warmRunning{false};
    QReadWriteLock m_queryGate;
    void warmQueryCache(const QString &reason);
    // 按日汇总表（record_day_counts）的一次性回填：维护线程后台逐天执行，中断后下次从断点继续
    void startDayCountsBackfill();
    std::atomic_bool m_dayCountsBackfillRunning{false};
    std::atomic_bool m_dayCountsReady{false};
};
