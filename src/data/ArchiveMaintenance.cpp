#include "data/ArchiveMaintenance.h"
#include "common/AgcUtils.h"
#include "common/AppLogger.h"
#include "data/DbSchema.h"
#include <QDir>
#include <QDirIterator>
#include <QRegularExpression>
#include <QFileInfo>
#include <QFile>
#include <QSet>
#include <QSqlQuery>
#include <QSqlError>
#include <QSqlRecord>
#include <QHash>
#include <QStandardPaths>
#include <QCoreApplication>
#include <QThread>
#include <QDate>

#include <algorithm>

namespace {
constexpr int kBatchSize = 500;

bool safeFile(const QString &path, const QStringList &roots)
{
    const QString absolute = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (!AgcUtils::isImageFile(absolute)) return false;
    for (const QString &raw : roots) {
        const QFileInfo info(raw);
        const QString root = info.canonicalFilePath();
        if (root.isEmpty() || info.isSymbolicLink() || root == QDir::rootPath()
            || root == QDir::homePath() || root == QCoreApplication::applicationDirPath()) continue;
        const QString relative = QDir(root).relativeFilePath(absolute);
        if (relative == ".." || relative.startsWith("../") || QDir::isAbsolutePath(relative)) continue;
        QString current = root;
        bool safe = true;
        for (const QString &component : relative.split('/')) {
            current = QDir(current).filePath(component);
            if (QFileInfo(current).isSymbolicLink()) { safe = false; break; }
        }
        if (safe) return true;
    }
    return false;
}

// 文件是否仍被记录引用：按实际路径（新记录存相对图像根目录的路径，旧记录及迁移前为绝对路径，两种都查），
// 或按图片名（仅限尚未关联实际路径的记录）
bool referenced(QSqlDatabase &db, const QString &path, const QString &relative, const QString &name, bool &ok)
{
    QSqlQuery refs(db);
    refs.prepare("SELECT 1 FROM record WHERE image_path=:path "
                 "UNION ALL SELECT 1 FROM record WHERE image_path=:rel "
                 "UNION ALL SELECT 1 FROM record WHERE imagename=:name AND (image_path IS NULL OR image_path='') "
                 "LIMIT 1");
    refs.bindValue(":path", path);
    refs.bindValue(":rel", relative);
    refs.bindValue(":name", name);
    ok = refs.exec();
    const bool found = ok && refs.next();
    refs.finish();
    return found;
}

QString csvField(const QVariant &value)
{
    if (value.isNull()) return QString();
    QString text = value.toString();
    if (text.contains(u',') || text.contains(u'"') || text.contains(u'\n') || text.contains(u'\r')) {
        text.replace(QStringLiteral("\""), QStringLiteral("\"\""));
        text = u'"' + text + u'"';
    }
    return text;
}

// 待删除记录按月份追加到 CSV；删除事务提交前 flush，写入失败则回滚删除，保证不丢数据
class RecordCsvArchive {
public:
    explicit RecordCsvArchive(const QString &dir) : m_dir(dir) {}
    ~RecordCsvArchive() { qDeleteAll(m_files); }
    RecordCsvArchive(const RecordCsvArchive &) = delete;
    RecordCsvArchive &operator=(const RecordCsvArchive &) = delete;
    bool enabled() const { return !m_dir.isEmpty(); }

    bool append(QSqlDatabase &db, const QString &where, const QList<QPair<QString, QVariant>> &binds,
                int &rows, QString &error)
    {
        QSqlQuery q(db);
        if (!q.prepare(QStringLiteral("SELECT * FROM record WHERE ") + where + QStringLiteral(" ORDER BY createtime"))) {
            error = q.lastError().text();
            return false;
        }
        for (const auto &bind : binds) q.bindValue(bind.first, bind.second);
        if (!q.exec()) { error = q.lastError().text(); return false; }
        const QSqlRecord columns = q.record();
        const int createIndex = columns.indexOf(QStringLiteral("createtime"));
        QStringList names;
        for (int i = 0; i < columns.count(); ++i) names << columns.fieldName(i);
        const QString header = names.join(u',');
        while (q.next()) {
            QString month = q.value(createIndex).toString().left(7);
            if (month.size() != 7 || month.at(4) != u'-') month = QStringLiteral("unknown");
            QFile *file = fileFor(month, header, error);
            if (!file) return false;
            QStringList fields;
            fields.reserve(columns.count());
            for (int i = 0; i < columns.count(); ++i) fields << csvField(q.value(i));
            const QByteArray line = (fields.join(u',') + QStringLiteral("\r\n")).toUtf8();
            if (file->write(line) != line.size()) { error = file->errorString(); return false; }
            ++rows;
        }
        return true;
    }

    bool flush(QString &error)
    {
        for (QFile *file : std::as_const(m_files)) {
            if (!file->flush()) { error = file->errorString(); return false; }
        }
        return true;
    }

private:
    QFile *fileFor(const QString &month, const QString &header, QString &error)
    {
        const QString key = month + u'|' + header;
        if (QFile *open = m_files.value(key)) return open;
        if (!QDir().mkpath(m_dir)) { error = QStringLiteral("无法创建归档目录 %1").arg(m_dir); return nullptr; }
        const QString path = ArchiveMaintenance::archiveFileFor(m_dir, month, header);
        auto *file = new QFile(path);
        const bool fresh = !file->exists() || file->size() == 0;
        if (!file->open(QIODevice::WriteOnly | QIODevice::Append)) {
            error = QStringLiteral("无法写入归档文件 %1: %2").arg(path, file->errorString());
            delete file;
            return nullptr;
        }
        if (fresh) {
            const QByteArray head = QByteArray("\xEF\xBB\xBF") + (header + QStringLiteral("\r\n")).toUtf8();
            if (file->write(head) != head.size()) { error = file->errorString(); delete file; return nullptr; }
        }
        m_files.insert(key, file);
        return file;
    }

    QString m_dir;
    QHash<QString, QFile *> m_files;
};
}

QString ArchiveMaintenance::archiveFileFor(const QString &csvArchiveDir, const QString &month, const QString &header)
{
    const QDir dir(csvArchiveDir);
    for (int n = 1; n < 100; ++n) {
        const QString path = dir.filePath(n == 1 ? QStringLiteral("record_%1.csv").arg(month)
                                                 : QStringLiteral("record_%1_%2.csv").arg(month).arg(n));
        QFile file(path);
        if (!file.exists() || file.size() == 0) return path;
        if (!file.open(QIODevice::ReadOnly)) continue;
        QByteArray first = file.readLine();
        if (first.startsWith("\xEF\xBB\xBF")) first.remove(0, 3);
        if (QString::fromUtf8(first).trimmed() == header) return path;
    }
    return dir.filePath(QStringLiteral("record_%1_overflow.csv").arg(month));
}

bool ArchiveMaintenance::cleanup(QSqlDatabase db, const QString &archiveRoot,
    const QStringList &roots, const QDateTime &cutoff, int &removed, bool &more, QString &error,
    CleanupStats *stats, const QString &csvArchiveDir, const QString &nasRoot)
{
    removed = 0; more = false;
    CleanupStats local;
    CleanupStats &s = stats ? *stats : local;
    s = {};
    if (!cutoff.isValid() || !db.isOpen()) { error = "数据库不可用"; return false; }
    const QString cutoffText = AgcUtils::formatDateTime(cutoff);

    // 候选组的扫描（整表分组，记录越多越慢）在写事务之外执行。若放在延迟事务（BEGIN）里，
    // 扫描期间主线程只要写入一批 TCP 数据，随后的首条写语句就会因读快照过期立即返回
    // "database is locked"（busy_timeout 不生效），整轮清理中止，数据越积越多。
    // 扫描与删除之间新到的记录不受影响：删除语句只删 cutoff 之前的记录，文件删除前还会再查引用。
    QSqlQuery select(db);
    select.prepare("SELECT COALESCE(NULLIF(image_path,''), imagename) AS image_key, "
                   "MAX(image_path IS NOT NULL AND image_path<>'') FROM record GROUP BY image_key "
                   "HAVING COUNT(*)=COUNT(datetime(createtime)) AND MAX(datetime(createtime)) < datetime(:cutoff) LIMIT 500");
    select.bindValue(":cutoff", cutoffText);
    if (!select.exec()) { error = select.lastError().text(); return false; }
    QStringList keys;
    QSet<QString> pathKeys; // 来自 image_path 列（实际落盘路径）的组
    while (select.next()) {
        keys.append(select.value(0).toString());
        if (select.value(1).toInt()) pathKeys.insert(keys.last());
    }
    select.finish();
    s.selected = keys.size();

    // 路径安全检查要访问文件系统，同样放在写事务之前，缩短持有写锁的时间（主线程入库会等这把锁）
    struct Group { QString key; QString path; bool safe; };
    QList<Group> groups;
    groups.reserve(keys.size());
    for (const auto &key : keys) {
        const bool pathKey = pathKeys.contains(key);
        // image_path 可能是相对图像根目录的路径（新记录）或绝对路径（旧记录），统一转为绝对路径
        QString path = pathKey ? AgcUtils::imagePathFromRecord(key, archiveRoot)
                               : QDir::cleanPath(QDir(archiveRoot).absoluteFilePath(key));
        // 本地已不存在：可能已按日期目录移到 NAS，按相同相对路径在 NAS 上删除
        if (!nasRoot.isEmpty() && !QFileInfo::exists(path)) {
            const QString relative = AgcUtils::toImageRootRelative(path, archiveRoot);
            if (relative != path) {
                const QString onNas = QDir::cleanPath(QDir(nasRoot).filePath(relative));
                if (QFileInfo::exists(onNas)) path = onNas;
            }
        }
        if (QFileInfo::exists(path + ".cv-pending")) continue; // 上传提交中，下轮再处理
        groups.append({key, path, !key.isEmpty() && safeFile(path, roots)});
    }

    // BEGIN IMMEDIATE 先拿写锁（受 busy_timeout 等待），之后的写入不会再因快照过期失败
    QSqlQuery begin(db);
    if (!begin.exec(QStringLiteral("BEGIN IMMEDIATE"))) { error = begin.lastError().text(); return false; }
    begin.finish();
    auto fail = [&](const QString &reason) { error = reason; db.rollback(); return false; };

    RecordCsvArchive archive(csvArchiveDir);
    const QString groupWhere = QStringLiteral(
        "(image_path=:key OR (imagename=:key AND (image_path IS NULL OR image_path=''))) "
        "AND datetime(createtime)<datetime(:cutoff)");
    QSqlQuery queue(db);
    queue.prepare("INSERT OR IGNORE INTO cleanup_files(path,imagename) VALUES(:path,:name)");
    QSqlQuery erase(db);
    erase.prepare(QStringLiteral("DELETE FROM record WHERE ") + groupWhere);
    for (const Group &group : std::as_const(groups)) {
        if (group.safe) {
            queue.bindValue(":path", group.path); queue.bindValue(":name", group.key);
            if (!queue.exec()) return fail(queue.lastError().text());
        } else {
            // 路径不在图像根目录内（历史数据中的绝对路径、../ 或非图片名）：保留文件，但必须删除记录，
            // 否则这些组每轮都会被重新选中，累计满一批后清理将永久停滞
            if (s.skippedUnsafe < 5)
                LOG_WARN("[CLEANUP] 图片路径不在图像根目录内，仅删除记录、保留文件: '{}'", group.key.left(256).toStdString());
            ++s.skippedUnsafe;
        }
        if (archive.enabled()) {
            QString archiveError;
            if (!archive.append(db, groupWhere, {{QStringLiteral(":key"), group.key}, {QStringLiteral(":cutoff"), cutoffText}},
                                s.recordsArchived, archiveError))
                return fail(QStringLiteral("归档过期记录失败，本轮未删除: %1").arg(archiveError));
        }
        erase.bindValue(":key", group.key); erase.bindValue(":cutoff", cutoffText);
        if (!erase.exec()) return fail(erase.lastError().text());
        s.recordsDeleted += erase.numRowsAffected();
    }
    queue.finish();
    erase.finish();
    QSqlQuery alerts(db);
    alerts.prepare("DELETE FROM alertrecord WHERE datetime(createtime)<datetime(:cutoff)");
    alerts.bindValue(":cutoff", cutoffText);
    if (!alerts.exec()) return fail(alerts.lastError().text());
    // TCP 重发去重表此前从不清理，只增不减；记录过期后其 requestId 也不再需要
    QSqlQuery requests(db);
    requests.prepare("DELETE FROM ingest_requests WHERE committed_at < :cutoff");
    requests.bindValue(":cutoff", cutoffText);
    if (!requests.exec()) return fail(requests.lastError().text());
    s.requestsDeleted = requests.numRowsAffected();
    // 归档文件先落盘再提交删除：提交失败时下轮会重复归档同一批记录（可接受），反之会丢数据
    {
        QString flushError;
        if (archive.enabled() && !archive.flush(flushError))
            return fail(QStringLiteral("归档文件写入失败，本轮未删除: %1").arg(flushError));
    }
    if (!db.commit()) return fail(db.lastError().text());
    if (s.skippedUnsafe > 5)
        LOG_WARN("[CLEANUP] 本轮共 {} 组图片路径不在图像根目录内，仅删除了记录", s.skippedUnsafe);

    // The committed queue survives failures between DB commit and file removal.
    // Recheck references on every retry, including records that arrived after a crash.
    QSqlQuery pending(db);
    if (!pending.exec("SELECT path,imagename FROM cleanup_files LIMIT 500")) { error = pending.lastError().text(); return false; }
    QList<QPair<QString,QString>> files;
    while (pending.next()) files.append({pending.value(0).toString(), pending.value(1).toString()});
    pending.finish();
    bool success = true;
    QStringList finished;
    for (const auto &file : files) {
        const auto &path = file.first;
        if (!safeFile(path, roots) || QFileInfo::exists(path + ".cv-pending")) { success = false; continue; }
        bool refsOk = false;
        QString relative = AgcUtils::toImageRootRelative(path, archiveRoot);
        if (relative == path && !nasRoot.isEmpty()) relative = AgcUtils::toImageRootRelative(path, nasRoot);
        const bool isReferenced = referenced(db, path, relative, file.second, refsOk);
        if (!refsOk) { success = false; continue; }
        if (!isReferenced && QFileInfo::exists(path) && !QFile::remove(path)) { success = false; continue; }
        finished << path;
        if (!isReferenced) { ++removed; ++s.filesDeleted; }
    }
    // 已处理的队列项在一个事务中移除；若此前崩溃，残留项下一轮会重新检查（文件已不存在则直接移除）
    if (!finished.isEmpty()) {
        if (!db.transaction()) {
            success = false;
        } else {
            QSqlQuery done(db);
            done.prepare("DELETE FROM cleanup_files WHERE path=:path");
            for (const QString &path : std::as_const(finished)) {
                done.bindValue(":path", path);
                if (!done.exec()) { success = false; break; }
            }
            if (!success || !db.commit()) { db.rollback(); success = false; }
        }
    }
    more = success && (keys.size() == kBatchSize || files.size() == kBatchSize);
    if (!success) error = "部分文件未删除，已保留恢复队列";
    return success;
}

int ArchiveMaintenance::sweepOrphans(QSqlDatabase db, const QStringList &managedRoots, const QDateTime &olderThan,
                                     int maxFiles, QString &error)
{
    if (!db.isOpen() || !olderThan.isValid() || maxFiles <= 0) { error = "数据库不可用"; return 0; }

    // 去重并去掉嵌套的根目录，避免同一文件被扫描两次
    QStringList roots;
    for (const QString &raw : managedRoots) {
        const QString canonical = QFileInfo(raw).canonicalFilePath();
        if (!canonical.isEmpty() && !roots.contains(canonical)) roots << canonical;
    }
    QStringList topRoots;
    for (const QString &root : roots) {
        bool nested = false;
        for (const QString &other : roots)
            if (other != root && root.startsWith(other + '/')) nested = true;
        if (!nested) topRoots << root;
    }

    // FTP 按接收日期把图片存进 yyyy-MM-dd 子目录：晚于 olderThan 当天的日期目录里不可能有超期文件，
    // 整个跳过，每天只需遍历超期日期的目录和旧版平铺存放的文件，而不是整个图像目录
    const QDate newestScannedDay = olderThan.date();
    static const QRegularExpression dayDir(QStringLiteral("^\\d{4}-\\d{2}-\\d{2}$"));
    int deleted = 0;
    for (const QString &root : std::as_const(topRoots)) {
        QStringList pendingDirs{root};
        while (!pendingDirs.isEmpty() && deleted < maxFiles) {
            const QString current = pendingDirs.takeLast();
            QDirIterator dirs(current, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
            while (dirs.hasNext()) {
                const QString sub = dirs.next();
                const QString name = dirs.fileName();
                if (dayDir.match(name).hasMatch()) {
                    const QDate day = QDate::fromString(name, QStringLiteral("yyyy-MM-dd"));
                    if (day.isValid() && day > newestScannedDay) continue;
                }
                pendingDirs << sub;
            }
            QDirIterator it(current, QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks);
            while (it.hasNext() && deleted < maxFiles) {
                const QString path = QDir::cleanPath(it.next());
                const QFileInfo info = it.fileInfo();
                if (info.fileName().startsWith('.') || !AgcUtils::isImageFile(path)) continue;
                if (info.lastModified() >= olderThan || QFileInfo::exists(path + ".cv-pending")) continue;
                if (!safeFile(path, {root})) continue;
                // 按实际路径或文件名任一被引用都保留（文件名匹配比清理更保守，覆盖未关联路径的历史记录）
                QSqlQuery refs(db);
                refs.prepare("SELECT 1 FROM record WHERE image_path=:path UNION ALL "
                             "SELECT 1 FROM record WHERE image_path=:rel UNION ALL "
                             "SELECT 1 FROM record WHERE imagename=:name LIMIT 1");
                refs.bindValue(":path", path);
                refs.bindValue(":rel", AgcUtils::toImageRootRelative(path, root));
                refs.bindValue(":name", info.fileName());
                if (!refs.exec()) { error = refs.lastError().text(); return deleted; }
                const bool used = refs.next();
                refs.finish();
                if (used) continue;
                if (QFile::remove(path)) {
                    ++deleted;
                    LOG_INFO("[CLEANUP] 删除超期未被引用的孤儿图片: {}", path.toStdString());
                }
            }
        }
    }
    return deleted;
}

ArchiveMaintenance::ImagePathMigration ArchiveMaintenance::migrateImagePathsToRelative(
    QSqlDatabase db, const QString &imageRoot, const std::atomic_bool *stop, int batchRows, int pauseMs)
{
    ImagePathMigration result;
    if (!db.isOpen() || imageRoot.trimmed().isEmpty()) {
        result.ok = false;
        result.error = QStringLiteral("数据库不可用或图像目录未设置");
        return result;
    }
    if (DBSchema::getConfigBool(db, QString::fromLatin1(kImagePathMigrationDoneKey), false)) {
        result.done = true;
        return result;
    }
    batchRows = qMax(1, batchRows);
    bool rowOk = false;
    qint64 lastRowId = DBSchema::getConfig(db, QString::fromLatin1(kImagePathMigrationRowKey)).toLongLong(&rowOk);
    if (!rowOk || lastRowId < 0) lastRowId = 0;

    auto fail = [&](const QString &reason) {
        result.ok = false;
        result.error = reason;
        db.rollback();
        return result;
    };
    while (!(stop && stop->load())) {
        // BEGIN IMMEDIATE 先拿写锁：读取与改写在同一快照内完成，写库线程同时补写的路径不会被覆盖
        QSqlQuery begin(db);
        if (!begin.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
            result.ok = false;
            result.error = begin.lastError().text();
            return result;
        }
        begin.finish();

        QSqlQuery maxQuery(db);
        if (!maxQuery.exec(QStringLiteral("SELECT COALESCE(MAX(rowid), 0) FROM record")) || !maxQuery.next())
            return fail(maxQuery.lastError().text());
        const qint64 maxRowId = maxQuery.value(0).toLongLong();
        maxQuery.finish();
        const qint64 upper = lastRowId + batchRows;

        // 按 rowid 区间取，而不是 "image_path 非空 LIMIT n"：升级前的大量记录 image_path 为空，
        // 后者每批都要从断点扫过这些行，写锁持有时间不可控
        QSqlQuery select(db);
        select.prepare(QStringLiteral("SELECT rowid, image_path FROM record WHERE rowid > :lo AND rowid <= :hi "
                                      "AND COALESCE(image_path, '') <> ''"));
        select.bindValue(QStringLiteral(":lo"), lastRowId);
        select.bindValue(QStringLiteral(":hi"), upper);
        if (!select.exec()) return fail(select.lastError().text());
        QList<QPair<qint64, QString>> changes;
        while (select.next()) {
            const QString stored = select.value(1).toString();
            const QString relative = AgcUtils::toImageRootRelative(stored, imageRoot);
            if (relative != stored) changes.append({select.value(0).toLongLong(), relative});
        }
        select.finish();

        QSqlQuery update(db);
        update.prepare(QStringLiteral("UPDATE record SET image_path = :path WHERE rowid = :id"));
        for (const auto &change : std::as_const(changes)) {
            update.bindValue(QStringLiteral(":path"), change.second);
            update.bindValue(QStringLiteral(":id"), change.first);
            if (!update.exec()) return fail(update.lastError().text());
        }
        update.finish();

        const bool finished = upper >= maxRowId;
        if (!DBSchema::setConfig(db, QString::fromLatin1(kImagePathMigrationRowKey), QString::number(qMin(upper, maxRowId)))
            || (finished && !DBSchema::setConfig(db, QString::fromLatin1(kImagePathMigrationDoneKey), QStringLiteral("1"))))
            return fail(QStringLiteral("保存迁移进度失败"));
        if (!db.commit()) return fail(db.lastError().text());

        lastRowId = qMin(upper, maxRowId);
        result.converted += changes.size();
        ++result.batches;
        if (finished) {
            result.done = true;
            break;
        }
        // 批次之间让出写锁，TCP 入库与图片回填不会被长时间阻塞
        if (pauseMs > 0) QThread::msleep(static_cast<unsigned long>(pauseMs));
    }
    return result;
}

namespace {
#ifdef Q_OS_WIN
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;
#else
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif

bool sameOrInside(const QString &path, const QString &base)
{
    if (path.compare(base, kPathCase) == 0) return true;
    QString prefix = base;
    if (!prefix.endsWith(u'/')) prefix += u'/';
    return path.startsWith(prefix, kPathCase);
}

QString canonicalOrClean(const QString &path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(info.absoluteFilePath()) : canonical;
}

// 本地文件移到 NAS：复制为临时文件、核对大小、改名，最后删除本地文件
enum class MoveOutcome { Moved, Failed, Conflict };
MoveOutcome moveFileToNas(const QString &source, const QString &target, qint64 &bytes, QString &error)
{
    const QFileInfo src(source);
    const qint64 size = src.size();
    const QFileInfo dst(target);
    if (dst.exists()) {
        if (!dst.isFile() || dst.size() != size) {
            error = QStringLiteral("NAS 上已有同名但大小不同的文件: %1").arg(target);
            return MoveOutcome::Conflict;
        }
        // 上次已复制完成、尚未删除本地文件
    } else {
        if (!QDir().mkpath(dst.absolutePath())) {
            error = QStringLiteral("无法创建 NAS 目录 %1").arg(dst.absolutePath());
            return MoveOutcome::Failed;
        }
        const QString temp = target + QStringLiteral(".cvpart");
        QFile::remove(temp);
        if (!QFile::copy(source, temp)) {
            error = QStringLiteral("复制到 NAS 失败: %1").arg(source);
            QFile::remove(temp);
            return MoveOutcome::Failed;
        }
        if (QFileInfo(temp).size() != size) {
            error = QStringLiteral("NAS 上的副本大小不一致: %1").arg(target);
            QFile::remove(temp);
            return MoveOutcome::Failed;
        }
        if (!QFile::rename(temp, target)) {
            error = QStringLiteral("NAS 上的临时文件改名失败: %1").arg(target);
            QFile::remove(temp);
            return MoveOutcome::Failed;
        }
    }
    if (!QFile::remove(source)) {
        error = QStringLiteral("已复制到 NAS，但本地文件删除失败（可能被占用），下次重试: %1").arg(source);
        return MoveOutcome::Failed;
    }
    bytes += size;
    return MoveOutcome::Moved;
}

// 自下而上删除已清空的目录；目录内仍有文件时 rmdir 会失败，从不递归删除
bool removeEmptyDirs(const QString &dir)
{
    QDirIterator subs(dir, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks | QDir::Hidden);
    QStringList children;
    while (subs.hasNext()) children << subs.next();
    for (const QString &child : std::as_const(children)) removeEmptyDirs(child);
    return QDir().rmdir(dir);
}
} // namespace

QString ArchiveMaintenance::validateNasRoot(const QString &localRoot, const QString &nasRoot)
{
    const QString trimmed = nasRoot.trimmed();
    if (trimmed.isEmpty()) return QStringLiteral("未设置 NAS 归档目录");
    if (!QDir::isAbsolutePath(QDir::fromNativeSeparators(trimmed)))
        return QStringLiteral("NAS 归档目录必须是完整路径，例如 \\\\NAS\\images 或 Z:\\images");
    const QFileInfo info(trimmed);
    if (!info.isDir()) return QStringLiteral("NAS 归档目录不存在或无法访问: %1").arg(trimmed);
    const QString nas = canonicalOrClean(trimmed);
    const QString local = canonicalOrClean(localRoot);
    if (sameOrInside(nas, local) || sameOrInside(local, nas))
        return QStringLiteral("NAS 归档目录不能与本地图像目录相同或互相包含");
    return QString();
}

ArchiveMaintenance::NasMoveStats ArchiveMaintenance::moveExpiredDaysToNas(
    const QString &localRoot, const QString &nasRoot, const QDate &moveBefore, const QDate &skipBefore,
    const std::atomic_bool *stop)
{
    NasMoveStats result;
    auto fail = [&](const QString &reason) { result.ok = false; result.error = reason; return result; };
    if (localRoot.trimmed().isEmpty() || !QFileInfo(localRoot).isDir()) return fail(QStringLiteral("本地图像目录不存在"));
    if (!moveBefore.isValid()) return fail(QStringLiteral("归档日期无效"));
    const QString invalid = validateNasRoot(localRoot, nasRoot);
    if (!invalid.isEmpty()) return fail(invalid);

    const QString nas = QDir::cleanPath(QFileInfo(nasRoot.trimmed()).absoluteFilePath());
    const QString marker = QDir(nas).filePath(QString::fromLatin1(kNasMarkerFile));
    if (!QFileInfo::exists(marker)) {
        QFile file(marker);
        if (!file.open(QIODevice::WriteOnly))
            return fail(QStringLiteral("NAS 归档目录不可写: %1").arg(file.errorString()));
        file.write("CarrierVision NAS image archive\n");
        file.close();
    }

    static const QRegularExpression dayDir(QStringLiteral("^\\d{4}-\\d{2}-\\d{2}$"));
    // 日期目录可能不在图像目录的第一层：客户端上传时自带子目录（如 images/yyyy-MM-dd/），
    // 落盘为 <图像目录>/images/yyyy-MM-dd。向下找两层子目录，不进入日期目录本身；相对路径原样搬到 NAS
    constexpr int kMaxParentDepth = 2;
    QList<QPair<QDate, QString>> days;
    QList<QPair<QString, int>> parents{{localRoot, 0}};
    while (!parents.isEmpty()) {
        const auto [parent, depth] = parents.takeFirst();
        QDirIterator dirs(parent, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
        while (dirs.hasNext()) {
            const QString path = dirs.next();
            const QString name = dirs.fileName();
            if (!dayDir.match(name).hasMatch()) {
                if (depth < kMaxParentDepth && !name.startsWith(u'.')) parents.append({path, depth + 1});
                continue;
            }
            const QDate day = QDate::fromString(name, QStringLiteral("yyyy-MM-dd"));
            if (!day.isValid() || day >= moveBefore) continue;
            if (skipBefore.isValid() && day < skipBefore) continue;
            days.append({day, path});
        }
    }
    std::sort(days.begin(), days.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

    // NAS 断开时每个文件都会失败：连续失败过多就停止本轮，避免长时间空转
    constexpr int kMaxConsecutiveFailures = 20;
    int consecutiveFailures = 0;
    const QDir localDir(localRoot);
    for (const auto &day : std::as_const(days)) {
        QDirIterator files(day.second, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
        QStringList sources;
        while (files.hasNext()) {
            const QString path = files.next();
            const QString name = files.fileName();
            if (name.startsWith(u'.') || name.endsWith(QStringLiteral(".cv-pending"))) continue;
            if (QFileInfo::exists(path + QStringLiteral(".cv-pending"))) continue;
            sources << path;
        }
        for (const QString &source : std::as_const(sources)) {
            if (stop && stop->load()) { result.stopped = true; return result; }
            const QString relative = localDir.relativeFilePath(source);
            if (relative.startsWith(QStringLiteral("..")) || QDir::isAbsolutePath(relative)) continue;
            QString error;
            switch (moveFileToNas(source, QDir(nas).filePath(relative), result.bytes, error)) {
            case MoveOutcome::Moved:
                ++result.files;
                consecutiveFailures = 0;
                break;
            case MoveOutcome::Conflict:
                ++result.conflicts;
                if (result.conflicts <= 5) LOG_WARN("[NAS] {}", error.toStdString());
                break;
            case MoveOutcome::Failed:
                ++result.failed;
                if (result.failed <= 5) LOG_WARN("[NAS] {}", error.toStdString());
                if (++consecutiveFailures >= kMaxConsecutiveFailures) {
                    result.ok = false;
                    result.error = QStringLiteral("连续 %1 个文件移动失败，本轮中止（NAS 可能已断开）: %2")
                                       .arg(kMaxConsecutiveFailures).arg(error);
                    return result;
                }
                break;
            }
        }
        if (removeEmptyDirs(day.second)) {
            ++result.days;
            LOG_INFO("[NAS] 日期目录已全部移到 NAS: {}", localDir.relativeFilePath(day.second).toStdString());
        }
    }
    if (result.failed > 0 || result.conflicts > 0) {
        result.ok = false;
        if (result.error.isEmpty())
            result.error = QStringLiteral("%1 个文件移动失败、%2 个文件与 NAS 上的同名文件冲突，已保留在本地")
                               .arg(result.failed).arg(result.conflicts);
    }
    return result;
}
