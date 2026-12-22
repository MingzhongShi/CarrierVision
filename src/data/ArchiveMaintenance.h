#pragma once
#include <QSqlDatabase>
#include <QStringList>
#include <QDateTime>
#include <atomic>
namespace ArchiveMaintenance {

struct CleanupStats {
    int selected = 0;        // 本轮选中的过期图片组
    int recordsDeleted = 0;  // 删除的检测记录
    int filesDeleted = 0;    // 删除的图片文件
    int skippedUnsafe = 0;   // 路径不在图像根目录内：只删记录、保留文件
    int requestsDeleted = 0; // 清除的过期 TCP 重发去重记录（ingest_requests）
    int recordsArchived = 0; // 删除前写入 CSV 归档的检测记录
};

// Deletes only DB-referenced, expired image files. Never deletes a directory.
// 记录按 imagename 与实际落盘路径分组（image_path 为空时为默认位置 <createtime 日期>/<imagename>）；路径不安全的组只删除记录，保证每轮都有进展。
// nasRoot 非空时，本地已不存在、已移到 NAS 归档目录的图片按相同的相对路径在 nasRoot 下删除
// （nasRoot 需同时列入 managedRoots 才允许删除其中的文件）。
bool cleanup(QSqlDatabase db, const QString &archiveRoot, const QStringList &managedRoots,
             const QDateTime &cutoff, int &removed, bool &more, QString &error,
             CleanupStats *stats = nullptr, const QString &csvArchiveDir = QString(),
             const QString &nasRoot = QString());

// csvArchiveDir 非空时，过期记录删除前按记录月份追加到 csvArchiveDir/record_yyyy-MM.csv
// （UTF-8 带 BOM，Excel 可直接打开）。列取 record 表当前全部列；表结构变化导致表头不同时
// 写入 record_yyyy-MM_2.csv 等新文件，不改动旧文件。返回某月应写入的文件路径。
QString archiveFileFor(const QString &csvArchiveDir, const QString &month, const QString &header);

// 文件是否仍被记录引用（只经 imagename 索引查找，不依赖 image_path 索引）。image_path 为 NULL 或空串的同名记录
// 一律视为引用；其余按 image_path（相对 imageRoot、绝对或相对 nasRoot）与 path 比较。knownName 为已知的 imagename，
// anyNameMatch 为真时与文件同名的记录不论 image_path 都算引用。ok 为假表示查询失败（此时按引用处理）
bool isImageReferenced(QSqlDatabase db, const QString &path, const QString &imageRoot, const QString &nasRoot,
                       const QString &knownName, bool anyNameMatch, bool &ok);

// 删除图像根目录下修改时间早于 olderThan、且没有任何记录引用的图片（孤儿文件）。
// 每次最多删除 maxFiles 个；返回删除数量。不删除目录、隐藏文件与仍有 .cv-pending 标记的文件。
int sweepOrphans(QSqlDatabase db, const QStringList &managedRoots, const QDateTime &olderThan,
                 int maxFiles, QString &error);

// 旧库迁移：record.image_path 中位于 imageRoot 内的绝对路径改写为相对图像根目录的路径
// （AgcUtils::toImageRootRelative，不在根目录内的路径保持不变）。按 rowid 区间分批，每批一个短写事务，
// 断点与完成标记随改写在同一事务内写入 system_config，中断（退出、断电、出错）后下次从断点继续，不会重复或遗漏。
// stop 置位时在批次之间停止。调用方负责迁移前备份数据库（见 AppController::runScheduledTasks）。
inline constexpr const char *kImagePathMigrationDoneKey = "db/imagePathRelativeDone";
inline constexpr const char *kImagePathMigrationRowKey = "db/imagePathRelativeRowId";
struct ImagePathMigration {
    bool ok = true;
    bool done = false;     // 已处理到表尾（或此前已完成）
    qint64 converted = 0;  // 本次改写的行数
    int batches = 0;
    QString error;
};
ImagePathMigration migrateImagePathsToRelative(QSqlDatabase db, const QString &imageRoot,
                                               const std::atomic_bool *stop = nullptr,
                                               int batchRows = 5000, int pauseMs = 20);

// NAS 归档：本地图像目录下早于 moveBefore 的 yyyy-MM-dd 日期目录，从最早的日期开始逐个文件移动到
// nasRoot 下同名的日期目录（保持相对路径不变，record.image_path 无需改写）。
// 每个文件先复制为 <目标>.cvpart、核对大小后改名，再删除本地文件；NAS 上已有同名同大小的文件视为
// 上次已复制完成，直接删除本地文件；同名但大小不同时不覆盖、保留本地文件。只删除已清空的本地日期目录。
// 早于 skipBefore 的日期目录不移动（即将被过期清理删除，不必占用 NAS 带宽）。
// 带 .cv-pending 标记（上传提交中）和隐藏文件不移动。stop 置位时在文件之间停止。
// 首次使用时在 nasRoot 下写入 .carriervision-archive 标记，过期清理据此允许删除 NAS 上的过期图片。
inline constexpr const char *kNasMarkerFile = ".carriervision-archive";
struct NasMoveStats {
    bool ok = true;          // 目录可用且没有失败的文件
    bool stopped = false;    // 因退出而中途停止
    int days = 0;            // 已全部移走（本地目录已删除）的日期目录
    int files = 0;           // 移动的文件
    qint64 bytes = 0;
    int failed = 0;          // 复制或删除失败、留在本地的文件
    int conflicts = 0;       // NAS 上已有同名但大小不同的文件，保留本地
    QString error;
};
// 校验 NAS 归档目录：非空、存在、不与本地图像目录相同或互相包含。通过返回空串
QString validateNasRoot(const QString &localRoot, const QString &nasRoot);
NasMoveStats moveExpiredDaysToNas(const QString &localRoot, const QString &nasRoot,
                                  const QDate &moveBefore, const QDate &skipBefore = QDate(),
                                  const std::atomic_bool *stop = nullptr);
}
