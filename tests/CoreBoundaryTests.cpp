#include <QtTest>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>

#include "common/AgcUtils.h"
#include "common/WheelIdentity.h"
#include "data/WeeklyReport.h"
#include <limits>
#include <cmath>
#include "data/DbSchema.h"
#include "app/ImageListModel.h"
#include "data/StatsService.h"
#include "data/SearchService.h"
#include "data/SettingsStore.h"
#include "ingest/IngestCoordinator.h"
#include "common/StorageMonitor.h"
#include "network/NetworkAccess.h"

#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QFileInfo>

class CoreBoundaryTests final : public QObject
{
    Q_OBJECT

private slots:
    void latestWheelImagePicksNewestRecordAndResolvesFile()
    {
        QTemporaryDir images;
        QVERIFY(images.isValid());
        {
            QFile file(images.filePath(QStringLiteral("new.png")));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("png");
        }
        const QString connection = QStringLiteral("LatestWheelImageTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
            db.setDatabaseName(":memory:");
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,imagename) VALUES"
                           "('2026-10-20 12:00:00',3,9,1,'old.png'),"
                           "('2026-10-21 08:00:00',3,9,0,'new.png'),"
                           "('2026-10-22 08:00:00',3,10,1,'other-wheel.png'),"
                           "('2026-10-22 08:00:00',4,9,1,'other-rack.png')"));
            const QVariantMap image = SearchService::latestWheelImage(db, 3, 9, images.path(), images.path());
            QCOMPARE(image.value("fileName").toString(), QStringLiteral("new.png"));
            QCOMPARE(image.value("result").toInt(), 0);
            QCOMPARE(image.value("time").toString(), QStringLiteral("2026-10-21 08:00:00"));
            QVERIFY(QFileInfo(image.value("filePath").toString()).isAbsolute());
            // 文件不在磁盘上时退回图片名，页面据此判断
            QCOMPARE(SearchService::latestWheelImage(db, 3, 10, images.path(), images.path()).value("filePath").toString(),
                     QStringLiteral("other-wheel.png"));
            QVERIFY(SearchService::latestWheelImage(db, 5, 9, images.path(), images.path()).isEmpty());
            QVERIFY(SearchService::latestWheelImage(db, 0, 9, images.path(), images.path()).isEmpty());
            QVERIFY(SearchService::latestWheelImage(db, 3, 17, images.path(), images.path()).isEmpty());
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void alertRackCountsTrackDispositionsAcrossAllWheels()
    {
        const QString connection = QStringLiteral("AlertRackCountsTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
            db.setDatabaseName(":memory:");
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,imagename) VALUES"
                           "('2026-10-20 12:00:00',3,1,0,'walk.png'),"
                           "('2026-10-20 12:00:00',3,9,0,'drive.png'),"
                           "('2026-10-20 12:00:00',3,9,0,'drive2.png'),"
                           "('2026-10-20 12:00:00',4,16,0,'other.png'),"
                           "('2026-10-19 12:00:00',3,1,0,'outside.png'),"
                           "('2026-10-20 12:00:00',3,2,1,'ok.png')"));
            auto operation = [&](const QString &kind, int rack, int wheel) {
                return SearchService::alertOperation(db, kind, "2026-10-20", "2026-10-20",
                                                     rack, wheel, 1, "", "");
            };
            auto racks = operation("racks", 0, 0);
            QVERIFY(racks.value("ok").toBool());
            auto rows = racks.value("rows").toList();
            QCOMPARE(rows.size(), 2);
            QCOMPARE(rows[0].toMap().value("rack").toInt(), 3);
            QCOMPARE(rows[0].toMap().value("pending").toInt(), 3);
            QCOMPARE(rows[0].toMap().value("handled").toInt(), 0);
            auto groups = operation("groups", 3, 0).value("rows").toList();
            QCOMPARE(groups.size(), 2);
            QCOMPARE(groups[0].toMap().value("wheel").toInt(), 1);
            QCOMPARE(groups[1].toMap().value("wheel").toInt(), 9);
            QCOMPARE(operation("handled", 3, 9).value("affected").toInt(), 2);
            rows = operation("racks", 0, 0).value("rows").toList();
            QCOMPARE(rows[0].toMap().value("pending").toInt(), 1);
            QCOMPARE(rows[0].toMap().value("handled").toInt(), 2);
            QCOMPARE(rows[0].toMap().value("count").toInt(), 3);
            QCOMPARE(rows[1].toMap().value("pending").toInt(), 1);
            QCOMPARE(operation("falseAlarm", 3, 1).value("affected").toInt(), 1);
            rows = operation("racks", 0, 0).value("rows").toList();
            QCOMPARE(rows[0].toMap().value("pending").toInt(), 0);
            QCOMPARE(rows[0].toMap().value("handled").toInt(), 2);
            QCOMPARE(rows[0].toMap().value("falseAlarm").toInt(), 1);
            QVERIFY(!operation("handled", 3, 0).value("ok").toBool());
            QVERIFY(!operation("image", 3, 0).value("ok").toBool());
            QVERIFY(!operation("groups", 0, 0).value("ok").toBool());
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void alertDispositionIsBoundedFinalAndPreservesDetection()
    {
        const QString connection = QStringLiteral("AlertDispositionTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
            db.setDatabaseName(":memory:");
            QVERIFY(db.open());
            // 模拟升级前的现场库，验证原地迁移及默认值。
            QSqlQuery q(db);
            QVERIFY(q.exec("CREATE TABLE record(createtime DATETIME NOT NULL, carrier_id INTEGER NOT NULL, "
                           "camera_id INTEGER DEFAULT 1, wheel_id INTEGER NOT NULL, result INTEGER, "
                           "distance REAL DEFAULT 0, dist_norm REAL DEFAULT 0, lower_tolerance REAL DEFAULT 0, "
                           "imagename TEXT NOT NULL, batch_id TEXT DEFAULT '')"));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,distance,imagename) VALUES"
                           "('2026-10-20 00:00:00',3,1,0,117.8,'first.png'),"
                           "('2026-10-20 23:59:59',3,1,0,116.5,'last.png'),"
                           "('2026-10-19 23:59:59',3,1,0,115.0,'outside.png'),"
                           "('2026-10-21 00:00:00',3,1,0,115.0,'future.png'),"
                           "('2026-10-20 12:00:00',4,1,0,114.0,'other-rack.png'),"
                           "('2026-10-20 12:00:00',3,2,0,114.0,'other-wheel.png'),"
                           "('2026-10-20 12:00:00',3,1,1,120.0,'ok.png')"));
            QVERIFY(DBSchema::ensureAllTables(db));
            QVERIFY(DBSchema::ensureAllTables(db));
            auto operation = [&](const QString &kind, const QString &start = "2026-10-20", const QString &end = "2026-10-20") {
                return SearchService::alertOperation(db, kind, start, end, 3, 1, 1, "", "");
            };
            QVERIFY(!operation("handled", "invalid").value("ok").toBool());
            QVERIFY(!operation("handled", "", "").value("ok").toBool());
            QVERIFY(!operation("handled", "2026-10-21", "2026-10-20").value("ok").toBool());
            QCOMPARE(operation("handled").value("affected").toInt(), 2);
            QCOMPARE(operation("handled").value("affected").toInt(), 0);
            QCOMPARE(operation("falseAlarm").value("affected").toInt(), 0);
            auto groups = operation("groups").value("rows").toList();
            QCOMPARE(groups.first().toMap().value("handled").toInt(), 2);
            QCOMPARE(groups.first().toMap().value("pending").toInt(), 0);
            // 新报警保持未处置，且误报操作不覆盖先前换轮的记录。
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,distance,imagename) "
                           "VALUES('2026-10-20 23:59:59',3,1,0,113.0,'new.png')"));
            QCOMPARE(operation("falseAlarm").value("affected").toInt(), 1);
            QVERIFY(q.exec("SELECT COUNT(*) FROM record WHERE is_handled=0 AND is_false_alarm=0"));
            QVERIFY(q.next()); QCOMPARE(q.value(0).toInt(), 5);
            QVERIFY(q.exec("SELECT result,distance,imagename FROM record WHERE is_handled=1 ORDER BY createtime"));
            QVERIFY(q.next()); QCOMPARE(q.value(0).toInt(), 0); QCOMPARE(q.value(1).toDouble(), 117.8);
            QCOMPARE(q.value(2).toString(), QStringLiteral("first.png"));
            QVERIFY(q.exec("SELECT result,distance FROM record WHERE is_false_alarm=1"));
            QVERIFY(q.next()); QCOMPARE(q.value(0).toInt(), 0); QCOMPARE(q.value(1).toDouble(), 113.0);
            QVERIFY(!q.exec("UPDATE record SET is_handled=0,is_false_alarm=1 WHERE is_handled=1"));
            QVERIFY(q.exec("SELECT COUNT(*) FROM alertrecord WHERE result=0"));
            QVERIFY(q.next()); QCOMPARE(q.value(0).toInt(), 0); // 新插入的旧时间 NG 不替换最新检测，人工处置也不改缓存
        }
        QSqlDatabase::removeDatabase(connection);
    }

    // 视觉端新报文的最小/最大实测与偏差值：旧库原地加列，旧行最小/最大回退到 distance、偏差值为空；
    // 新的 NG 记录经触发器把三列一起带进 alertrecord
    void measurementColumnsMigrateInPlaceAndFeedAlerts()
    {
        const QString connection = QStringLiteral("MeasurementMigrationTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
            db.setDatabaseName(":memory:");
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec("CREATE TABLE record(createtime DATETIME NOT NULL, carrier_id INTEGER NOT NULL, "
                           "camera_id INTEGER NOT NULL DEFAULT 1, wheel_id INTEGER NOT NULL, result INTEGER, "
                           "distance REAL NOT NULL DEFAULT 0, dist_norm REAL NOT NULL DEFAULT 0, "
                           "lower_tolerance REAL NOT NULL DEFAULT 0, imagename TEXT NOT NULL, batch_id TEXT DEFAULT '', "
                           "image_path TEXT)"));
            QVERIFY(q.exec("CREATE TABLE alertrecord(createtime DATETIME NOT NULL, carrier_id INTEGER NOT NULL, "
                           "camera_id INTEGER NOT NULL DEFAULT 1, wheel_id INTEGER NOT NULL, result INTEGER, "
                           "distance REAL NOT NULL DEFAULT 0, dist_norm REAL NOT NULL DEFAULT 0, "
                           "lower_tolerance REAL NOT NULL DEFAULT 0, imagename TEXT NOT NULL, UNIQUE(carrier_id, wheel_id))"));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,distance,dist_norm,imagename) "
                           "VALUES('2026-11-01 08:00:00',7,9,1,117.8,120.0,'old.jpg')"));
            QVERIFY(q.exec("INSERT INTO alertrecord(createtime,carrier_id,wheel_id,result,distance,dist_norm,imagename) "
                           "VALUES('2026-11-01 08:00:00',7,10,0,110.5,120.0,'old-ng.jpg')"));
            QVERIFY(DBSchema::ensureAllTables(db));
            QVERIFY(DBSchema::ensureAllTables(db)); // 重复启动不重复加列

            for (const QString &table : {QStringLiteral("record"), QStringLiteral("alertrecord")}) {
                QStringList columns;
                QVERIFY(q.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table)));
                while (q.next()) columns << q.value(1).toString();
                QVERIFY2(columns.contains("min_value") && columns.contains("max_value") && columns.contains("deviation"),
                         qPrintable(table));
            }

            const auto page = [&](const QString &table) {
                int total = 0;
                QVector<ImageItem> items;
                const auto filter = SearchService::buildRecordFilter(QStringLiteral("2026-11-01"), QStringLiteral("2026-11-30"), 7, QString());
                if (!SearchService::queryRecordPage(db, table, filter, 1, 10, QString(), QString(), total, items)) return QVector<ImageItem>();
                return items;
            };
            QVector<ImageItem> items = page(QStringLiteral("record"));
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.first().min_value, 117.8);
            QCOMPARE(items.first().max_value, 117.8);
            QCOMPARE(items.first().dist_norm, 120.0);
            QVERIFY(std::isnan(items.first().deviation)); // 旧行没有偏差值，界面显示为占位符
            items = page(QStringLiteral("alertrecord"));
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.first().min_value, 110.5);
            QVERIFY(std::isnan(items.first().deviation));

            // 新 NG 记录：触发器复制最小/最大/偏差值；同轮位再次 NG 时更新
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,distance,dist_norm,imagename,min_value,max_value,deviation) "
                           "VALUES('2026-11-16 14:24:51',7,10,0,118.632,155.0,'new-ng.jpg',118.632,151.107,-3.893)"));
            QVERIFY(q.exec("SELECT min_value,max_value,deviation,dist_norm,imagename FROM alertrecord WHERE carrier_id=7 AND wheel_id=10"));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toDouble(), 118.632);
            QCOMPARE(q.value(1).toDouble(), 151.107);
            QCOMPARE(q.value(2).toDouble(), -3.893);
            QCOMPARE(q.value(3).toDouble(), 155.0);
            QCOMPARE(q.value(4).toString(), QStringLiteral("new-ng.jpg"));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,distance,dist_norm,imagename,min_value,max_value,deviation) "
                           "VALUES('2026-11-16 15:00:00',7,10,0,117.0,155.0,'newer-ng.jpg',117.0,150.0,-5.0)"));
            items = page(QStringLiteral("alertrecord"));
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.first().min_value, 117.0);
            QCOMPARE(items.first().max_value, 150.0);
            QCOMPARE(items.first().deviation, -5.0);
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void alertImagesPageBeyond200AndRetainDisposedEvidence()
    {
        const QString connection = QStringLiteral("AlertImagesTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
            db.setDatabaseName(":memory:");
            QVERIFY(db.open()); QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            q.prepare("INSERT INTO record(createtime,carrier_id,wheel_id,result,imagename,image_path) "
                      "VALUES('2026-10-20 12:00:00',3,1,0,?,?)");
            for (int i = 0; i < 205; ++i) {
                q.bindValue(0, QStringLiteral("%1.png").arg(i, 3, 10, QLatin1Char('0')));
                q.bindValue(1, QStringLiteral("images/%1.png").arg(i, 3, 10, QLatin1Char('0')));
                QVERIFY(q.exec());
            }
            // 大小写不敏感去重，同名但不同落盘版本保留。
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,wheel_id,result,imagename,image_path) VALUES"
                           "('2026-10-20 12:00:00',3,1,0,'000.PNG','IMAGES/000.PNG'),"
                           "('2026-10-20 12:00:00',3,1,0,'000.png','images/000_v2.png'),"
                           "('2026-10-19 12:00:00',3,1,0,'outside.png','images/outside.png')"));
            auto image = [&](int page) {
                return SearchService::alertOperation(db, "image", "2026-10-20", "2026-10-20", 3, 1, page, "", "");
            };
            const auto first = image(1);
            QVERIFY(first.value("ok").toBool()); QCOMPARE(first.value("total").toInt(), 206);
            QVERIFY(first.value("image").toMap().value("url").toString().isEmpty()); // 缺图也可追溯
            const auto last = image(206);
            QCOMPARE(last.value("page").toInt(), 206);
            QCOMPARE(last.value("image").toMap().value("name").toString(), QStringLiteral("204.png"));
            QCOMPARE(image(999).value("page").toInt(), 206);
            QVERIFY(SearchService::alertOperation(db, "handled", "2026-10-20", "2026-10-20", 3, 1, 1, "", "").value("ok").toBool());
            QCOMPARE(image(206).value("total").toInt(), 206);
            const auto empty = SearchService::alertOperation(db, "image", "2026-10-20", "2026-10-20", 3, 2, 1, "", "");
            QCOMPARE(empty.value("total").toInt(), 0);
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void wheelIdentityKeepsPhysicalWheelAndRejectsInvalidValues()
    {
        // 协议口径：wheelId 就是轮位，1～8 走行轮、9～16 驱动轮，不做偏移
        for (int index = 1; index <= 8; ++index) {
            QCOMPARE(WheelIdentity::position(index), index);
            QCOMPARE(WheelIdentity::position(index + 8), index + 8);
            QCOMPARE(WheelIdentity::typeIndex(index), index);
            QCOMPARE(WheelIdentity::typeIndex(index + 8), index);
            QCOMPARE(WheelIdentity::typeName(index), QStringLiteral("走行轮"));
            QCOMPARE(WheelIdentity::typeName(index + 8), QStringLiteral("驱动轮"));
            QCOMPARE(WheelIdentity::label(index), QStringLiteral("轮位%1/走行轮%1").arg(index));
            QCOMPARE(WheelIdentity::label(index + 8), QStringLiteral("轮位%1/驱动轮%2").arg(index + 8).arg(index));
        }
        for (int raw = 1; raw <= 16; ++raw) {
            QCOMPARE(WheelIdentity::rawId(WheelIdentity::position(raw)), raw);
            QCOMPARE(WheelIdentity::rawForTag(WheelIdentity::tagName(raw)), raw);
            QCOMPARE(WheelIdentity::position(QString::number(raw)), WheelIdentity::position(raw));
        }
        const QVariantList invalid = {QVariant(), 0, 17, -1, 1.5, true, QString(), QStringLiteral("1x"),
                                      std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()};
        for (const auto &value : invalid) {
            QCOMPARE(WheelIdentity::position(value), 0);
            QCOMPARE(WheelIdentity::rawId(value), 0);
            QCOMPARE(WheelIdentity::typeIndex(value), 0);
            QVERIFY(WheelIdentity::tagName(value).isEmpty());
        }
        QCOMPARE(WheelIdentity::logName(0), QStringLiteral("全部"));
        QCOMPARE(WheelIdentity::logName(3), QStringLiteral("走行轮3"));
        QCOMPARE(WheelIdentity::logName(10), QStringLiteral("驱动轮2"));
        QCOMPARE(WheelIdentity::logName(17), QStringLiteral("17"));
        QCOMPARE(WheelIdentity::rewriteLogWheel(QStringLiteral(
                     "报警处置完成，操作员=张三，架号=3，轮位=10，操作=误报，日期=2026-11-08 至 2026-11-14，更新记录=1")),
                 QStringLiteral("报警处置完成，操作员=张三，架号=3，轮位=驱动轮2，操作=误报，日期=2026-11-08 至 2026-11-14，更新记录=1"));
        QCOMPARE(WheelIdentity::rewriteLogWheel(QStringLiteral("报警处置被拒绝，架号=7，轮位=2：请填写处置人员")),
                 QStringLiteral("报警处置被拒绝，架号=7，轮位=走行轮2：请填写处置人员"));
        QCOMPARE(WheelIdentity::rewriteLogWheel(QStringLiteral("报警处置完成，架号=1，轮位=驱动轮1，更新记录=2")),
                 QStringLiteral("报警处置完成，架号=1，轮位=驱动轮1，更新记录=2"));
        QCOMPARE(WheelIdentity::rewriteLogWheel(QStringLiteral("报警处置失败，架号=1，轮位=0")),
                 QStringLiteral("报警处置失败，架号=1，轮位=全部"));
        QCOMPARE(WheelIdentity::csvIdentity(1), QStringLiteral("1,1,walk,1"));
        QCOMPARE(WheelIdentity::csvIdentity(9), QStringLiteral("9,9,drive,1"));
        for (const QString &name : {QString(), QStringLiteral("相机1"), QStringLiteral("驱动轮9"),
                                    QStringLiteral("走行轮0"), QStringLiteral("走行轮1abc")})
            QCOMPARE(WheelIdentity::rawForTag(name), 0);
    }

    void displayUpgradeKeepsCalibrationKeysAndWeeklyGroups()
    {
        const QString connectionName = QStringLiteral("wheel-upgrade");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            const QVariantList standards = {101, 102, 103, 104, 105, 106, 107, 108};
            QVERIFY(SettingsStore::saveRackWheelDistances(db, 3, standards));
            const QVariantList loaded = SettingsStore::rackWheelDistances(db, 3);
            QCOMPARE(loaded.size(), 8);
            QCOMPARE(loaded.first().toString(), QStringLiteral("101.00"));
            QCOMPARE(loaded.last().toString(), QStringLiteral("108.00"));
            QSqlQuery q(db);
            QVERIFY(q.exec("SELECT standard_distance FROM carrier_wheel_norm WHERE carrier_id=3 AND wheel_id=16"));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toDouble(), 108.0); // 驱动轮8 保存在轮位 16
            QVERIFY(q.exec("SELECT standard_distance FROM carrier_wheel_norm WHERE carrier_id=3 AND wheel_id=1"));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toDouble(), 10.0); // 走行轮轮位未被标定覆盖
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) VALUES"
                           "('2026-09-07 10:00:00',3,1,9,1,'drive.png'),"
                           "('2026-09-07 10:00:00',3,2,1,0,'walk.png')"));
            QVERIFY(WeeklyReport::generateForWeek(db, QDate(2026, 9, 7)));
            QVERIFY(q.exec("SELECT drivers_filename,deformed_filename FROM weekly_reports"));
            QVERIFY(q.next());
            const QDir dataDir(QCoreApplication::applicationDirPath() + QStringLiteral("/data"));
            QFile drive(dataDir.filePath(q.value(0).toString()));
            QFile walk(dataDir.filePath(q.value(1).toString()));
            QVERIFY(drive.open(QIODevice::ReadOnly));
            QVERIFY(walk.open(QIODevice::ReadOnly));
            const QByteArray driveCsv = drive.readAll();
            const QByteArray walkCsv = walk.readAll();
            QVERIFY(driveCsv.startsWith("carrier_id,wheel_id,position_no,wheel_type,type_index,"));
            QVERIFY(driveCsv.contains("3,9,9,drive,1,1,0,1,0.0000"));
            QVERIFY(walkCsv.contains("3,1,1,walk,1,0,1,1,1.0000"));
            QVERIFY(!driveCsv.contains(",walk,"));
            QVERIFY(!walkCsv.contains(",drive,"));
            drive.close();
            walk.close();
            // 已有周报不因显示升级被覆盖或重复登记。
            QVERIFY(drive.open(QIODevice::Append));
            drive.write("legacy-preserved");
            drive.close();
            QVERIFY(WeeklyReport::generateForWeek(db, QDate(2026, 9, 7)));
            QVERIFY(drive.open(QIODevice::ReadOnly));
            QVERIFY(drive.readAll().endsWith("legacy-preserved"));
            drive.close();
            QVERIFY(q.exec("SELECT COUNT(*) FROM weekly_reports"));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 1);
            QVERIFY(drive.remove());
            QVERIFY(walk.remove());
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    void modelRejectsOutOfRangeSlots()
    {
        ImageListModel model;
        ImageItem item;

        QVERIFY(!model.updateSlotItem(-1, item));
        QVERIFY(!model.updateSlotItem(1000, item));
        QCOMPARE(model.count(), 0);

        QVERIFY(model.updateSlotItem(11, item));
        QCOMPARE(model.count(), 12);
    }

    void modelDynamicallyResizes()
    {
        ImageListModel model;
        QVector<ImageItem> valid(12);
        model.setItems(valid);
        QCOMPARE(model.count(), 12);

        QVector<ImageItem> valid16(16);
        model.setItems(valid16);
        QCOMPARE(model.count(), 16);
    }

    void dateParserRejectsInvalidCalendarDates()
    {
        QVERIFY(!AgcUtils::parseFlexibleDateTime(QStringLiteral("2026-02-31"), false).isValid());
        QVERIFY(!AgcUtils::parseFlexibleDateTime(QStringLiteral("not-a-date"), false).isValid());
        QVERIFY(AgcUtils::parseFlexibleDateTime(QStringLiteral("2024-02-29"), false).isValid());
    }

    void alertRecordLifecycleFollowsLatestTimestamp()
    {
        const QString connectionName = QStringLiteral("TestBoundaryDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) "
                "VALUES(:time,1,1,1,:result,:image)"));
            auto addRecord = [&insert](const QString &time, int result, const QString &image) {
                insert.bindValue(QStringLiteral(":time"), time);
                insert.bindValue(QStringLiteral(":result"), result);
                insert.bindValue(QStringLiteral(":image"), image);
                return insert.exec();
            };

            QVERIFY(addRecord(QStringLiteral("2026-09-04T10:00:00"), 0, QStringLiteral("new-ng.jpg")));
            QVERIFY(addRecord(QStringLiteral("2026-09-04T09:00:00"), 0, QStringLiteral("old-ng.jpg")));

            QSqlQuery alert(db);
            QVERIFY(alert.exec(QStringLiteral("SELECT imagename FROM alertrecord WHERE carrier_id=1 AND wheel_id=1")));
            QVERIFY(alert.next());
            QCOMPARE(alert.value(0).toString(), QStringLiteral("new-ng.jpg"));

            // 迟到的旧 OK 不能清除更新的 NG；更新的 OK 才能清除。
            QVERIFY(addRecord(QStringLiteral("2026-09-04T09:30:00"), 1, QStringLiteral("old-ok.jpg")));
            QVERIFY(alert.exec(QStringLiteral("SELECT COUNT(*) FROM alertrecord")));
            QVERIFY(alert.next());
            QCOMPARE(alert.value(0).toInt(), 1);

            QVERIFY(addRecord(QStringLiteral("2026-09-04T11:00:00"), 1, QStringLiteral("new-ok.jpg")));
            QVERIFY(alert.exec(QStringLiteral("SELECT COUNT(*) FROM alertrecord")));
            QVERIFY(alert.next());
            QCOMPARE(alert.value(0).toInt(), 0);
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    void statsServiceAggregatesByWheelGroupAndRack()
    {
        const QString connectionName = QStringLiteral("TestStatsDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) "
                "VALUES(:time,:rack,1,:wheel,:result,:image)"));
            int serial = 0;
            auto add = [&](const QString &time, int rack, int wheel, int result) {
                insert.bindValue(QStringLiteral(":time"), time);
                insert.bindValue(QStringLiteral(":rack"), rack);
                insert.bindValue(QStringLiteral(":wheel"), wheel);
                insert.bindValue(QStringLiteral(":result"), result);
                insert.bindValue(QStringLiteral(":image"), QStringLiteral("img%1.jpg").arg(++serial));
                return insert.exec();
            };
            QVERIFY(add(QStringLiteral("2026-09-04 10:00:00"), 3, 1, 1));
            QVERIFY(add(QStringLiteral("2026-09-04 10:00:01"), 3, 2, 0));
            QVERIFY(add(QStringLiteral("2026-09-04 10:00:02"), 3, 10, 0));
            QVERIFY(add(QStringLiteral("2026-09-04 10:00:03"), 5, 1, 0));
            QVERIFY(add(QStringLiteral("2026-09-06 10:00:00"), 3, 1, 0)); // 时间范围外

            const QString start = QStringLiteral("2026-09-04");
            const QString end = QStringLiteral("2026-09-05");

            const QVariantList walk = StatsService::wheelGroupRackStats(db, start, end, 1, 8);
            QCOMPARE(walk.size(), 50);
            QCOMPARE(walk.at(2).toMap().value("ok").toLongLong(), 1);
            QCOMPARE(walk.at(2).toMap().value("ng").toLongLong(), 1);
            QCOMPARE(walk.at(2).toMap().value("loss").toDouble(), 50.0);
            QCOMPARE(walk.at(4).toMap().value("ng").toLongLong(), 1);

            const QVariantList drive = StatsService::wheelGroupRackStats(db, start, end, 9, 16);
            QCOMPARE(drive.size(), 50);
            QCOMPARE(drive.at(2).toMap().value("ng").toLongLong(), 1);
            QCOMPARE(drive.at(2).toMap().value("ok").toLongLong(), 0);

            const QVariantList byRack = StatsService::wheelRackResultStats(db, start, end, 1, QStringLiteral("NG"));
            QCOMPARE(byRack.at(4).toMap().value("count").toInt(), 1);
            QCOMPARE(byRack.at(4).toMap().value("percent").toDouble(), 100.0);

            const QVariantList driveSlots = StatsService::rackWheelResultStats(db, start, end, 3, QStringLiteral("NG"), 0);
            QCOMPARE(driveSlots.size(), 8);
            QCOMPARE(driveSlots.at(1).toMap().value("wheel").toInt(), 10);
            QCOMPARE(driveSlots.at(1).toMap().value("count").toInt(), 1);
            const QVariantList walkSlots = StatsService::rackWheelResultStats(db, start, end, 3, QStringLiteral("NG"), 1);
            QCOMPARE(walkSlots.at(1).toMap().value("wheel").toInt(), 2);
            QCOMPARE(walkSlots.at(1).toMap().value("count").toInt(), 1);

            const QVariantList photos = StatsService::rackPhotoCounts(db);
            QCOMPARE(photos.at(2).toMap().value("count").toInt(), 2);

            // 未指定架号时取最新入库记录的架号
            const QVariantMap overview = StatsService::homepageCurrentDetection(db, 0);
            QCOMPARE(overview.value("rack").toInt(), 3);
            QCOMPARE(overview.value("totalCount").toInt(), 4);
            QCOMPARE(overview.value("ngCount").toInt(), 3);
            QCOMPARE(overview.value("drive").toList().size(), 8);

            // 轮系汇总：默认输出 1~8；连续 8 个轮号时输出该范围；按架号过滤
            const QVariantList gear = StatsService::gearSum(db, start, end, QString(), {});
            QCOMPARE(gear.size(), 8);
            QCOMPARE(gear.at(0).toMap().value("ok").toInt(), 1);
            QCOMPARE(gear.at(0).toMap().value("ng").toInt(), 1);
            QCOMPARE(gear.at(1).toMap().value("ng").toInt(), 1);
            const QVariantList driveGear = StatsService::gearSum(db, start, end, QString(), {9, 10, 11, 12, 13, 14, 15, 16});
            QCOMPARE(driveGear.at(1).toMap().value("wheel").toInt(), 10);
            QCOMPARE(driveGear.at(1).toMap().value("ng").toInt(), 1);
            const QVariantList rackGear = StatsService::gearSum(db, start, end, QStringLiteral("3"), {});
            QCOMPARE(rackGear.at(0).toMap().value("ok").toInt(), 1);
            QCOMPARE(rackGear.at(0).toMap().value("ng").toInt(), 0);

            bool known = true;
            StatsService::run(db, QStringLiteral("noSuchStats"), {}, &known);
            QVERIFY(!known);
            StatsService::run(db, QStringLiteral("driveWheelRackStats"), {start}, &known);
            QVERIFY(!known);
            const QVariant viaRun = StatsService::run(db, QStringLiteral("driveWheelRackStats"), {start, end}, &known);
            QVERIFY(known);
            QCOMPARE(viaRun.toList(), drive);
            QCOMPARE(StatsService::run(db, QStringLiteral("walkingWheelRackStats"), {start, end}, &known).toList(), walk);
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    void searchServiceFiltersAndPagesRecords()
    {
        const QString connectionName = QStringLiteral("TestSearchDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            QTemporaryDir archive;
            QVERIFY(archive.isValid());
            QFile present(archive.filePath(QStringLiteral("present.png")));
            QVERIFY(present.open(QIODevice::WriteOnly));
            present.close();

            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) "
                "VALUES(:time,:rack,1,:wheel,:result,:image)"));
            // 架 2 的 16 个轮各一条，轮 5 为 NG；第 1 条使用存在的图片
            for (int wheel = 1; wheel <= 16; ++wheel) {
                insert.bindValue(QStringLiteral(":time"), QStringLiteral("2026-09-04 10:00:%1").arg(wheel, 2, 10, QLatin1Char('0')));
                insert.bindValue(QStringLiteral(":rack"), 2);
                insert.bindValue(QStringLiteral(":wheel"), wheel);
                insert.bindValue(QStringLiteral(":result"), wheel == 5 ? 0 : 1);
                insert.bindValue(QStringLiteral(":image"), wheel == 1 ? QStringLiteral("present.png")
                                                                      : QStringLiteral("missing_%1.png").arg(wheel));
                QVERIFY(insert.exec());
            }

            auto count = [&](const SearchService::RecordFilter &filter) {
                int total = -1;
                QVector<ImageItem> items;
                if (!SearchService::queryRecordPage(db, QStringLiteral("record"), filter, 1, 50,
                                                    archive.path(), QString(), total, items))
                    return -1;
                return total;
            };
            const QString start = QStringLiteral("2026-09-04");
            const QString end = QStringLiteral("2026-09-04");
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QString())), 16);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("0"))), 16);
            // 操作员输入的轮位直接作为查询键；记录与图片按同一轮位查询。
            for (int position : {1, 8, 9, 16}) {
                const int raw = WheelIdentity::rawId(position);
                auto filter = SearchService::buildRecordFilter(start, end, 2, QString::number(raw));
                int total = 0;
                QVector<ImageItem> items;
                QVERIFY(SearchService::queryRecordPage(db, QStringLiteral("record"), filter, 1, 10,
                                                       archive.path(), QString(), total, items));
                QCOMPARE(total, 1);
                QCOMPARE(items.first().wheelId, raw);
                QCOMPARE(items.first().slot, raw);
                QCOMPARE(items.first().fileName, raw == 1 ? QStringLiteral("present.png")
                                                          : QStringLiteral("missing_%1.png").arg(raw));
                QCOMPARE(items.first().result, raw == 5 ? 0 : 1);
            }
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("DRIVE"))), 8);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("WALK"))), 8);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("1, 3,99"))), 2);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("7"))), 1);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 0, QStringLiteral("17"))), 0);
            QCOMPARE(count(SearchService::buildRecordFilter(start, end, 3, QString())), 0);
            QCOMPARE(count(SearchService::buildRecordFilter(QStringLiteral("2026-09-05"), QString(), 0, QString())), 0);

            int result = -1;
            QVERIFY(SearchService::parseResultFilter(QStringLiteral(" ng "), result));
            QCOMPARE(result, 0);
            QVERIFY(!SearchService::parseResultFilter(QStringLiteral("ALL"), result));
            SearchService::RecordFilter ngOnly = SearchService::buildRecordFilter(start, end, 2, QString());
            ngOnly.where << QStringLiteral("result = :res");
            ngOnly.binds.append({QStringLiteral(":res"), 0});
            QCOMPARE(count(ngOnly), 1);

            // 分页按时间倒序，第 2 页（每页 5 条）从轮 11 开始
            int total = 0;
            QVector<ImageItem> page;
            QVERIFY(SearchService::queryRecordPage(db, QStringLiteral("record"),
                SearchService::buildRecordFilter(start, end, 0, QString()), 2, 5,
                archive.path(), QString(), total, page));
            QCOMPARE(total, 16);
            QCOMPARE(page.size(), 5);
            QCOMPARE(page.first().wheelId, 11);
            QCOMPARE(page.last().wheelId, 7);

            // 只有存在的图片才得到路径
            page.clear();
            QVERIFY(SearchService::queryRecordPage(db, QStringLiteral("record"),
                SearchService::buildRecordFilter(start, end, 0, QStringLiteral("1,2")), 1, 10,
                archive.path(), QString(), total, page));
            QCOMPARE(page.size(), 2);
            QCOMPARE(page.at(1).wheelId, 1);
            QCOMPARE(page.at(1).filePath, QFileInfo(present).absoluteFilePath());
            QVERIFY(page.at(0).filePath.isEmpty());
            QCOMPARE(page.at(0).fileName, QStringLiteral("missing_2.png"));
            QVERIFY(SearchService::resolveImagePath(QStringLiteral("images/present.png"), archive.path(), QString()).endsWith(QStringLiteral("present.png")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    void recordImageFoundInDateSubdirectory()
    {
        // FTP 按接收日期存入 yyyy-MM-dd 子目录；记录未关联落盘路径时按记录日期（前后一天）查找
        QTemporaryDir archive;
        QVERIFY(archive.isValid());
        QVERIFY(QDir().mkpath(archive.filePath(QStringLiteral("2026-09-12"))));
        QFile image(archive.filePath(QStringLiteral("2026-09-12/late.png")));
        QVERIFY(image.open(QIODevice::WriteOnly));
        image.write("x");
        image.close();
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("late.png"), archive.path(), QString(),
                                                  QStringLiteral("2026-09-12 08:00:00")).endsWith(QStringLiteral("2026-09-12/late.png")));
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("late.png"), archive.path(), QString(),
                                                  QStringLiteral("2026-09-13 00:00:05")).endsWith(QStringLiteral("2026-09-12/late.png")));
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("late.png"), archive.path(), QString(),
                                                  QStringLiteral("2026-09-20 08:00:00")).isEmpty());
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("late.png"), archive.path(), QString()).isEmpty());
    }

    void emptyImagePathResolvesDefaultLocationFirst()
    {
        // image_path 为空串（默认位置）或 NULL：直接按 <图像目录>/<记录日期>/<imagename> 找到
        SearchService::clearImageLookupCache();
        QTemporaryDir archive;
        QVERIFY(archive.isValid());
        QVERIFY(QDir().mkpath(archive.filePath(QStringLiteral("2026-12-01"))));
        QFile image(archive.filePath(QStringLiteral("2026-12-01/def.png")));
        QVERIFY(image.open(QIODevice::WriteOnly));
        image.write("x");
        image.close();
        // 同名文件同时放在前一天目录里：必须先命中记录当天的默认位置
        QVERIFY(QDir().mkpath(archive.filePath(QStringLiteral("2026-11-30"))));
        QFile decoy(archive.filePath(QStringLiteral("2026-11-30/def.png")));
        QVERIFY(decoy.open(QIODevice::WriteOnly));
        decoy.close();
        for (const QString &stored : {QString(), QStringLiteral(""), QStringLiteral("  ")}) {
            QVERIFY(SearchService::resolveRecordImage(stored, QStringLiteral("def.png"), archive.path(), QString(),
                                                      QStringLiteral("2026-12-01 23:59:59"))
                        .endsWith(QStringLiteral("2026-12-01/def.png")));
        }
        SearchService::clearImageLookupCache();
    }

    void daySummaryAnswersWholeDayCountsAndStatsLikeDetail()
    {
        const QString connection = QStringLiteral("DaySummaryTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QVERIFY(DBSchema::dayCountsReady(db));
            QSqlQuery q(db);
            QVERIFY(q.prepare("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) VALUES(?,?,1,?,?,?)"));
            int serial = 0;
            for (int day = 1; day <= 5; ++day) {
                for (int rack = 1; rack <= 4; ++rack) {
                    for (int wheel = 1; wheel <= 16; wheel += 3) {
                        const int result = (day + rack + wheel) % 4 == 0 ? 0 : 1;
                        q.addBindValue(QStringLiteral("2026-12-0%1 %2:%3:00").arg(day).arg(8 + wheel % 10, 2, 10, QLatin1Char('0'))
                                           .arg(rack * 7 % 60, 2, 10, QLatin1Char('0')));
                        q.addBindValue(rack);
                        q.addBindValue(wheel);
                        q.addBindValue(result);
                        q.addBindValue(QStringLiteral("img%1.png").arg(++serial));
                        QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
                    }
                }
            }
            q.finish();

            const auto count = [&](const SearchService::RecordFilter &filter, bool *summarized) {
                int total = -1;
                QVector<ImageItem> items;
                SearchService::PageTiming timing;
                if (!SearchService::queryRecordPage(db, QStringLiteral("record"), filter, 1, 5, QString(), QString(),
                                                    total, items, -1, &timing))
                    return -1;
                *summarized = timing.summarized;
                return total;
            };
            const auto detail = [&](const SearchService::RecordFilter &filter) {
                QSqlQuery c(db);
                if (!c.prepare(QStringLiteral("SELECT COUNT(*) FROM record") + filter.clause())) return -1;
                filter.bind(c);
                return c.exec() && c.next() ? c.value(0).toInt() : -1;
            };
            struct Case { QString start, end; int rack; QString wheels; int result; };
            const QList<Case> cases{
                {"2026-12-02", "2026-12-04", 0, QString(), -1}, {"2026-12-01", "2026-12-05", 3, QString(), -1},
                {"2026-12-02", "2026-12-02", 0, "DRIVE", -1}, {"2026-12-01", "2026-12-03", 2, "WALK", 0},
                {"2026-12-01", "2026-12-05", 0, "4", 1}, {"2026-12-03", "2026-12-05", 1, "1,10,13", -1},
                {"2026-12-01 00:00:00", "2026-12-03 23:59:59", 0, QString(), 0}, {"", "", 0, QString(), -1}};
            for (const Case &c : cases) {
                auto filter = SearchService::buildRecordFilter(c.start, c.end, c.rack, c.wheels);
                if (c.result >= 0) filter.addDimension(QStringLiteral("result = :res"), QStringLiteral(":res"), c.result);
                bool summarized = false;
                const int expected = detail(filter);
                QVERIFY(expected > 0 || c.result >= 0);
                QCOMPARE(count(filter, &summarized), expected);
                QVERIFY2(summarized, qPrintable(c.start + " " + c.wheels));
            }
            // 不能按日汇总：非整天边界、图片名条件、汇总表未回填完成
            {
                bool summarized = true;
                const auto partial = SearchService::buildRecordFilter("2026-12-02 09:00:00", "2026-12-04", 0, QString());
                QCOMPARE(count(partial, &summarized), detail(partial));
                QVERIFY(!summarized);
                auto keyword = SearchService::buildRecordFilter("2026-12-02", "2026-12-04", 0, QString());
                keyword.addDetailOnly(QStringLiteral("imagename LIKE :filename"), QStringLiteral(":filename"), QStringLiteral("%img1%"));
                summarized = true;
                QCOMPARE(count(keyword, &summarized), detail(keyword));
                QVERIFY(!summarized);
            }

            // 统计页四个函数：汇总表与明细结果完全一致
            const auto stats = [&]() {
                QVariantList all;
                all << QVariant(StatsService::wheelGroupRackStats(db, "2026-12-02", "2026-12-04", 9, 16))
                    << QVariant(StatsService::wheelGroupRackStats(db, "2026-12-01", "2026-12-05", 1, 8))
                    << QVariant(StatsService::wheelRackResultStats(db, "2026-12-01", "2026-12-03", 10, "OK"))
                    << QVariant(StatsService::wheelRackResultStats(db, "2026-12-01", "2026-12-05", 4, "NG"))
                    << QVariant(StatsService::rackWheelResultStats(db, "2026-12-02", "2026-12-05", 2, "OK", 0))
                    << QVariant(StatsService::rackWheelResultStats(db, "2026-12-01", "2026-12-05", 3, "NG", 1))
                    << QVariant(StatsService::gearSum(db, "2026-12-01", "2026-12-05", "", {}))
                    << QVariant(StatsService::gearSum(db, "2026-12-02", "2026-12-03", "2",
                                                      {9, 10, 11, 12, 13, 14, 15, 16}))
                    << QVariant(StatsService::gearSum(db, "2026-12-02 10:00:00", "2026-12-04", "", {}));
                return all;
            };
            const QVariantList summary = stats();
            QVERIFY(DBSchema::setConfig(db, DBSchema::kDayCountsReadyKey, QStringLiteral("0")));
            QVERIFY(!DBSchema::dayCountsReady(db));
            const QVariantList fromDetail = stats();
            QCOMPARE(summary, fromDetail);
            qint64 nonZero = 0;
            for (const QVariant &list : summary)
                for (const QVariant &row : list.toList()) {
                    const QVariantMap m = row.toMap();
                    nonZero += m.value("ok").toLongLong() + m.value("ng").toLongLong() + m.value("count").toLongLong();
                }
            QVERIFY(nonZero > 0);
            // 未回填完成时数据页也回退到明细 COUNT
            bool summarized = true;
            const auto filter = SearchService::buildRecordFilter("2026-12-01", "2026-12-05", 0, QString());
            QCOMPARE(count(filter, &summarized), detail(filter));
            QVERIFY(!summarized);
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void recordPageReusesTotalAndHidesWalkWheelMeasurements()
    {
        const QString connection = QStringLiteral("PageTotalTest");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            // 走行轮：新记录测量为 NULL、旧记录为 0；驱动轮有测量值
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,distance,dist_norm,imagename) VALUES"
                           "('2026-12-01 08:00:00',1,1,1,1,0,0,'old_walk.png'),"
                           "('2026-12-01 08:00:01',1,1,2,0,0,0,'new_walk.png')"));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,distance,dist_norm,imagename,"
                           "min_value,max_value,deviation) VALUES('2026-12-01 08:00:02',1,5,9,1,118.5,120,'drive.png',118.5,121.5,1.5)"));
            const auto filter = SearchService::buildRecordFilter(QStringLiteral("2026-12-01"), QStringLiteral("2026-12-01"), 0, QString());
            int total = 0;
            QVector<ImageItem> items;
            SearchService::PageTiming timing;
            QVERIFY(SearchService::queryRecordPage(db, QStringLiteral("record"), filter, 1, 10, QString(), QString(),
                                                   total, items, -1, &timing));
            QVERIFY(timing.counted);
            QCOMPARE(total, 3);
            QCOMPARE(items.size(), 3);
            for (const ImageItem &item : std::as_const(items)) {
                if (item.wheelId <= 8) {
                    QVERIFY2(std::isnan(item.min_value) && std::isnan(item.max_value) && std::isnan(item.dist_norm)
                             && std::isnan(item.deviation), qPrintable(item.fileName));
                } else {
                    QCOMPARE(item.min_value, 118.5);
                    QCOMPARE(item.max_value, 121.5);
                    QCOMPARE(item.dist_norm, 120.0);
                    QCOMPARE(item.deviation, 1.5);
                }
            }
            // 翻页：给出已知总数时不执行 COUNT，原样返回该总数
            items.clear();
            QVERIFY(SearchService::queryRecordPage(db, QStringLiteral("record"), filter, 2, 2, QString(), QString(),
                                                   total, items, 42, &timing));
            QVERIFY(!timing.counted);
            QCOMPARE(total, 42);
            QCOMPARE(items.size(), 1);
            // 缓存键随过滤条件变化
            QVERIFY(filter.cacheKey(QStringLiteral("record"))
                    != SearchService::buildRecordFilter(QStringLiteral("2026-12-01"), QStringLiteral("2026-12-02"), 0, QString())
                           .cacheKey(QStringLiteral("record")));
            QVERIFY(filter.cacheKey(QStringLiteral("record")) != filter.cacheKey(QStringLiteral("alertrecord")));
            QVERIFY(WheelIdentity::hasMeasurement(9) && !WheelIdentity::hasMeasurement(8) && !WheelIdentity::hasMeasurement(0));
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void missingImageCachedUntilFtpStoresIt()
    {
        // 找不到的图片短时间内不重复查找；FTP 收到同名图片后立即可见
        SearchService::clearImageLookupCache();
        QTemporaryDir archive;
        QVERIFY(archive.isValid());
        const QString time = QStringLiteral("2026-09-12 08:00:00");
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("later.png"), archive.path(), QString(), time).isEmpty());

        QVERIFY(QDir().mkpath(archive.filePath(QStringLiteral("2026-09-12"))));
        const QString path = archive.filePath(QStringLiteral("2026-09-12/later.png"));
        QFile image(path);
        QVERIFY(image.open(QIODevice::WriteOnly));
        image.write("x");
        image.close();
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("later.png"), archive.path(), QString(), time).isEmpty());

        SearchService::noteImageStored(path);
        QVERIFY(SearchService::resolveRecordImage(QString(), QStringLiteral("later.png"), archive.path(), QString(), time)
                    .endsWith(QStringLiteral("2026-09-12/later.png")));
        SearchService::clearImageLookupCache();
    }

    void storedPathInMovedDirectoryFallsBackToImageDirectory()
    {
        // 历史图片目录被移走：记录中的旧绝对路径失效，按图片名在当前图像目录找到
        SearchService::clearImageLookupCache();
        QTemporaryDir archive;
        QVERIFY(archive.isValid());
        QFile image(archive.filePath(QStringLiteral("moved.png")));
        QVERIFY(image.open(QIODevice::WriteOnly));
        image.write("x");
        image.close();
        const QString stale = archive.filePath(QStringLiteral("old-root/2026-09-12/moved.png"));
        QVERIFY(QFileInfo(stale).isAbsolute());
        QCOMPARE(SearchService::resolveRecordImage(stale, QStringLiteral("moved.png"), archive.path(), QString(),
                                                   QStringLiteral("2026-09-12 08:00:00")),
                 QFileInfo(image.fileName()).absoluteFilePath());
        SearchService::clearImageLookupCache();
    }

    void relativeImagePathResolvesAgainstImageRoot()
    {
        // 新记录 image_path 存相对图像根目录的路径：按当前图像目录解析；整个目录搬迁后仍能找到
        SearchService::clearImageLookupCache();
        QTemporaryDir archive;
        QVERIFY(archive.isValid());
        QVERIFY(QDir().mkpath(archive.filePath(QStringLiteral("2026-09-12"))));
        QFile image(archive.filePath(QStringLiteral("2026-09-12/stored_v2.png")));
        QVERIFY(image.open(QIODevice::WriteOnly));
        image.write("x");
        image.close();
        // 文件名与 imagename 不同（_v2 防重名），只有 image_path 能找到
        QCOMPARE(SearchService::resolveRecordImage(QStringLiteral("2026-09-12/stored_v2.png"), QStringLiteral("stored.png"),
                                                   archive.path(), QString(), QStringLiteral("2026-09-12 08:00:00")),
                 QFileInfo(image.fileName()).absoluteFilePath());
        QCOMPARE(AgcUtils::imagePathFromRecord(QStringLiteral("2026-09-12/a.png"), QStringLiteral("/data/images")),
                 QStringLiteral("/data/images/2026-09-12/a.png"));
        QCOMPARE(AgcUtils::imagePathFromRecord(QStringLiteral("/old/images/a.png"), QStringLiteral("/data/images")),
                 QStringLiteral("/old/images/a.png"));
        QVERIFY(AgcUtils::imagePathFromRecord(QString(), QStringLiteral("/data/images")).isEmpty());
        SearchService::clearImageLookupCache();
    }

    void wheelCountsFollowInsertsDeletesAndMigration()
    {
        // 计数表随插入、删除维护；旧库（没有计数表）升级时按现有记录补全
        const QString connectionName = QStringLiteral("TestWheelCountsDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) VALUES"
                           "('2026-09-04 10:00:00',7,1,1,1,'a.png'),('2026-09-04 10:01:00',7,1,1,0,'b.png'),"
                           "('2026-09-04 10:02:00',7,1,9,0,'c.png'),('2026-09-04 10:03:00',8,1,1,1,'d.png')"));
            auto counts = [&](int rack, int wheel) {
                QSqlQuery c(db);
                c.prepare("SELECT total, ng FROM carrier_wheel_counts WHERE carrier_id=:r AND wheel_id=:w");
                c.bindValue(":r", rack); c.bindValue(":w", wheel);
                if (!c.exec() || !c.next()) return QPair<int, int>(-1, -1);
                return QPair<int, int>(c.value(0).toInt(), c.value(1).toInt());
            };
            QCOMPARE(counts(7, 1), qMakePair(2, 1));
            QCOMPARE(counts(7, 9), qMakePair(1, 1));
            QCOMPARE(StatsService::rackPhotoCounts(db).at(6).toMap().value("count").toInt(), 2);
            QCOMPARE(StatsService::homepageCurrentDetection(db, 7).value("totalCount").toInt(), 3);
            QCOMPARE(StatsService::homepageCurrentDetection(db, 7).value("ngCount").toInt(), 2);

            QVERIFY(q.exec("DELETE FROM record WHERE imagename='b.png'"));
            QCOMPARE(counts(7, 1), qMakePair(1, 0));

            // 模拟升级前的库：没有计数表时重新初始化，按现有记录补全
            QVERIFY(q.exec("DROP TABLE carrier_wheel_counts"));
            QVERIFY(q.exec("DROP TRIGGER trg_record_counts_insert"));
            QVERIFY(q.exec("DROP TRIGGER trg_record_counts_delete"));
            QVERIFY(q.exec("DROP TRIGGER trg_record_counts_update"));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) VALUES"
                           "('2026-09-04 10:04:00',7,1,1,0,'e.png')"));
            QVERIFY(DBSchema::ensureAllTables(db));
            QCOMPARE(counts(7, 1), qMakePair(2, 1));
            QCOMPARE(counts(8, 1), qMakePair(1, 0));
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename) VALUES"
                           "('2026-09-04 10:05:00',7,1,1,1,'f.png')"));
            QCOMPARE(counts(7, 1), qMakePair(3, 1));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    void driveWheelDeviationMatrixUsesLatestRecord()
    {
        // 偏差矩阵取每个架号、驱动轮最后一次记录的偏差值；走行轮不出现；最后一次为旧报文（无偏差）时为空
        const QString connectionName = QStringLiteral("TestDeviationMatrixDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));
            QSqlQuery q(db);
            QVERIFY(q.exec("INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,imagename,deviation) VALUES"
                           "('2026-11-19 10:00:00',5,1,9,1,'a.jpg',-3.5),"
                           "('2026-11-19 11:00:00',5,1,9,0,'b.jpg',-21.25),"
                           "('2026-11-19 09:00:00',5,1,10,1,'c.jpg',-12.0),"
                           "('2026-11-19 10:00:00',5,1,1,1,'d.jpg',-30.0),"
                           "('2026-11-19 10:00:00',6,1,16,1,'e.jpg',-1.0),"
                           "('2026-11-19 12:00:00',6,1,16,1,'f.jpg',NULL)"));

            auto toMap = [](const QVariantList &rows) {
                QMap<QString, QVariantMap> out;
                for (const QVariant &row : rows) {
                    const QVariantMap m = row.toMap();
                    out.insert(QStringLiteral("%1:%2").arg(m.value("rack").toInt()).arg(m.value("wheel").toInt()), m);
                }
                return out;
            };
            auto check = [&](const QMap<QString, QVariantMap> &cells) {
                QCOMPARE(cells.size(), 3);
                QVERIFY(!cells.contains(QStringLiteral("5:1")));
                QCOMPARE(cells.value(QStringLiteral("5:9")).value("deviation").toDouble(), -21.25);
                QCOMPARE(cells.value(QStringLiteral("5:9")).value("result").toInt(), 0);
                QCOMPARE(cells.value(QStringLiteral("5:9")).value("time").toString(), QStringLiteral("2026-11-19 11:00:00"));
                QCOMPARE(cells.value(QStringLiteral("5:10")).value("deviation").toDouble(), -12.0);
                QVERIFY(cells.value(QStringLiteral("6:16")).value("deviation").isNull());
            };
            check(toMap(StatsService::rackDriveWheelDeviation(db)));
            bool known = false;
            check(toMap(StatsService::run(db, QStringLiteral("rackDriveWheelDeviation"), {}, &known).toList()));
            QVERIFY(known);

            // 没有状态缓存表的库回退到直接查 record
            QVERIFY(q.exec("DROP TRIGGER trg_record_wheel_status"));
            QVERIFY(q.exec("DROP TABLE carrier_wheel_status"));
            check(toMap(StatsService::rackDriveWheelDeviation(db)));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    // 偏差矩阵底色：> 红色阈值为红；< 蓝色阈值为蓝（优先于黄）；< 黄色阈值为黄；其余不着色；边界值不着色
    void deviationLevelColoursByThresholds()
    {
        const SettingsStore::DeviationThresholds t{10.0, -10.0, -20.0};
        QCOMPARE(SettingsStore::deviationLevel(10.01, t), QStringLiteral("red"));
        QCOMPARE(SettingsStore::deviationLevel(25.0, t), QStringLiteral("red"));
        QCOMPARE(SettingsStore::deviationLevel(10.0, t), QStringLiteral("normal"));
        QCOMPARE(SettingsStore::deviationLevel(0.0, t), QStringLiteral("normal"));
        QCOMPARE(SettingsStore::deviationLevel(-10.0, t), QStringLiteral("normal"));
        QCOMPARE(SettingsStore::deviationLevel(-10.01, t), QStringLiteral("yellow"));
        QCOMPARE(SettingsStore::deviationLevel(-20.0, t), QStringLiteral("yellow"));
        QCOMPARE(SettingsStore::deviationLevel(-20.01, t), QStringLiteral("blue"));
        QCOMPARE(SettingsStore::deviationLevel(-300.0, t), QStringLiteral("blue"));
        QCOMPARE(SettingsStore::deviationLevel(std::numeric_limits<double>::quiet_NaN(), t), QStringLiteral("none"));
        QCOMPARE(SettingsStore::deviationLevel(std::numeric_limits<double>::infinity(), t), QStringLiteral("none"));
    }

    void deviationThresholdsRoundTripAndValidate()
    {
        const QString connectionName = QStringLiteral("TestDeviationThresholdDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            // 未配置时为默认 10 / -10 / -20
            SettingsStore::DeviationThresholds t = SettingsStore::loadDeviationThresholds(db);
            QCOMPARE(t.red, 10.0);
            QCOMPARE(t.yellow, -10.0);
            QCOMPARE(t.blue, -20.0);

            // 旧库只有黄色(warn)/旧红色(danger)两个键：沿用为黄色 / 蓝色，红色上限取默认
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("deviation/warnThreshold"), QStringLiteral("-8")));
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("deviation/dangerThreshold"), QStringLiteral("-16")));
            t = SettingsStore::loadDeviationThresholds(db);
            QCOMPARE(t.red, 10.0);
            QCOMPARE(t.yellow, -8.0);
            QCOMPARE(t.blue, -16.0);

            QVERIFY(SettingsStore::saveDeviationThresholds(db, 6.5, -8.5, -15.25));
            t = SettingsStore::loadDeviationThresholds(db);
            QCOMPARE(t.red, 6.5);
            QCOMPARE(t.yellow, -8.5);
            QCOMPARE(t.blue, -15.25);

            // 红色须为正，且蓝 < 黄 < 红；非有限值和超范围值拒绝，保留原值
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 0.0, -10.0, -20.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, -1.0, -10.0, -20.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 10.0, -20.0, -10.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 10.0, -10.0, -10.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 5.0, 5.0, -10.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 5.0, 8.0, -10.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, std::numeric_limits<double>::quiet_NaN(), -10.0, -20.0));
            QVERIFY(!SettingsStore::saveDeviationThresholds(db, 10.0, -10.0, -5000.0));
            QCOMPARE(SettingsStore::loadDeviationThresholds(db).red, 6.5);

            // 库中被改坏的值回到默认
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("deviation/dangerThreshold"), QStringLiteral("abc")));
            t = SettingsStore::loadDeviationThresholds(db);
            QCOMPARE(t.red, 10.0);
            QCOMPARE(t.yellow, -10.0);
            QCOMPARE(t.blue, -20.0);
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    void alertHandlersRoundTripAndNormalize()
    {
        const QString connectionName = QStringLiteral("TestAlertHandlersDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            // 现场旧库没有名单：返回空列表
            QVERIFY(SettingsStore::loadAlertHandlers(db).isEmpty());

            // 折叠空白（含换行）、去掉空名和重复名（不区分大小写），保持添加顺序
            QVERIFY(SettingsStore::saveAlertHandlers(db, {QStringLiteral(" 张三 "), QStringLiteral("李\n四"),
                                                          QString(), QStringLiteral("   "), QStringLiteral("张三"),
                                                          QStringLiteral("Wang"), QStringLiteral("wang")}));
            const QStringList expected{QStringLiteral("张三"), QStringLiteral("李 四"), QStringLiteral("Wang")};
            QCOMPARE(SettingsStore::loadAlertHandlers(db), expected);

            // 姓名限长；名单限人数
            QCOMPARE(SettingsStore::normalizeAlertHandlerName(QString(40, QChar('A'))).size(),
                     SettingsStore::kMaxAlertHandlerNameLength);
            QStringList many;
            for (int i = 0; i < SettingsStore::kMaxAlertHandlers + 5; ++i) many.append(QStringLiteral("人员%1").arg(i));
            QVERIFY(SettingsStore::saveAlertHandlers(db, many));
            QCOMPARE(SettingsStore::loadAlertHandlers(db).size(), SettingsStore::kMaxAlertHandlers);

            // 损坏的配置值不导致崩溃，按空名单处理
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("alert/handlers"), QStringLiteral("not-json")));
            QVERIFY(SettingsStore::loadAlertHandlers(db).isEmpty());
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("alert/handlers"), QStringLiteral("[\"甲\", 3, null]")));
            QCOMPARE(SettingsStore::loadAlertHandlers(db), QStringList{QStringLiteral("甲")});
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    void settingsStoreRoundTripsAndValidates()
    {
        const QString connectionName = QStringLiteral("TestSettingsDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            // 默认配置：建表时写入 agc 账户、端口 21、槽位 1:1
            SettingsStore::FtpSettings loaded = SettingsStore::loadFtpSettings(db, 2121);
            QCOMPARE(loaded.port, 21);
            QVERIFY(loaded.users.contains(QStringLiteral("agc")));
            QCOMPARE(loaded.slotMapping, SettingsStore::defaultSlotMapping());

            SettingsStore::FtpSettings changed = loaded;
            changed.port = 2222;
            changed.root = QStringLiteral("/data/upload");
            changed.users = {{QStringLiteral("cam1"), AgcUtils::encodePassword(QStringLiteral("pw"))}};
            changed.slotMapping[0] = 14;
            QString error;
            QVERIFY(SettingsStore::saveFtpSettings(db, changed, error));
            loaded = SettingsStore::loadFtpSettings(db, 21);
            QCOMPARE(loaded.port, 2222);
            QCOMPARE(loaded.root, QStringLiteral("/data/upload"));
            QCOMPARE(loaded.users.keys(), QStringList{QStringLiteral("cam1")});
            QCOMPARE(loaded.slotMapping.at(0), 14);

            // 越界端口回退到调用方默认值，根目录为文件系统根时清空，历史 archive 目录迁移为 images
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("ftp/port"), QStringLiteral("70000")));
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("ftp/rootDirectory"), QDir::rootPath()));
            loaded = SettingsStore::loadFtpSettings(db, 2121);
            QCOMPARE(loaded.port, 2121);
            QVERIFY(loaded.root.isEmpty());
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("ftp/rootDirectory"), QStringLiteral("archive")));
            SettingsStore::loadFtpSettings(db, 21);
            QCOMPARE(DBSchema::getConfig(db, QStringLiteral("ftp/rootDirectory")), QStringLiteral("images"));

            // 相对路径原样保存，按程序目录（而非工作目录）解析；程序目录内的绝对路径转为相对路径
            QCOMPARE(SettingsStore::loadFtpSettings(db, 21).root, QStringLiteral("images"));
            const QString appDir = QDir::cleanPath(QCoreApplication::applicationDirPath());
            QCOMPARE(AgcUtils::resolveAppPath(QStringLiteral("images")), appDir + QStringLiteral("/images"));
            QCOMPARE(AgcUtils::toAppRelativePath(appDir + QStringLiteral("/images")), QStringLiteral("images"));
            const QString outside = QDir::cleanPath(QDir::tempPath() + QStringLiteral("/cv-upload"));
            QCOMPARE(AgcUtils::toAppRelativePath(outside), outside);
            QCOMPARE(AgcUtils::toAppRelativePath(appDir), appDir);

            // 明文存储的 FTP 账户在加载时升级为哈希，原密码仍可验证
            QSqlQuery plain(db);
            QVERIFY(plain.exec(QStringLiteral("UPDATE ftp_users SET password_hash = 'legacy-pass' WHERE username = 'cam1'")));
            loaded = SettingsStore::loadFtpSettings(db, 21);
            QVERIFY(loaded.users.value(QStringLiteral("cam1")).startsWith(QStringLiteral("sha256$")));
            QVERIFY(AgcUtils::verifyEncodedPassword(QStringLiteral("legacy-pass"), loaded.users.value(QStringLiteral("cam1"))));
            QVERIFY(plain.exec(QStringLiteral("SELECT password_hash FROM ftp_users WHERE username = 'cam1'")) && plain.next());
            QVERIFY(plain.value(0).toString().startsWith(QStringLiteral("sha256$")));

            QVERIFY(DBSchema::setConfig(db, QStringLiteral("security/settingsPassword"), QStringLiteral("plain-admin")));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("plain-admin")));
            QVERIFY(DBSchema::getConfig(db, QStringLiteral("security/settingsPassword")).startsWith(QStringLiteral("sha256$")));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("plain-admin")));

            QVERIFY(SettingsStore::resetSettingsPassword(db));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("123456")));
            QVERIFY(!SettingsStore::changeSettingsPassword(db, QStringLiteral("123456"), QStringLiteral("short")));
            QVERIFY(!SettingsStore::changeSettingsPassword(db, QStringLiteral("wrong"), QStringLiteral("long-enough")));
            QVERIFY(SettingsStore::changeSettingsPassword(db, QStringLiteral("123456"), QStringLiteral("long-enough")));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("long-enough")));
            QVERIFY(!SettingsStore::verifySettingsPassword(db, QStringLiteral("123456")));

            const QVariantList before = SettingsStore::rackWheelDistances(db, 4);
            QCOMPARE(before.size(), 8);
            // 维护口令：默认未设置；设置需当前设置密码；可单独授权重置设置密码
            QVERIFY(!SettingsStore::hasMaintenancePassword(db));
            QVERIFY(!SettingsStore::verifyMaintenancePassword(db, QString()));
            QVERIFY(!SettingsStore::resetSettingsPasswordAuthorized(db, QStringLiteral("wrong")));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("long-enough")));
            QVERIFY(!SettingsStore::setMaintenancePassword(db, QStringLiteral("wrong"), QStringLiteral("maint-code")));
            QVERIFY(!SettingsStore::setMaintenancePassword(db, QStringLiteral("long-enough"), QStringLiteral("short")));
            QVERIFY(!SettingsStore::setMaintenancePassword(db, QStringLiteral("long-enough"), QStringLiteral("long-enough")));
            QVERIFY(SettingsStore::setMaintenancePassword(db, QStringLiteral("long-enough"), QStringLiteral("maint-code")));
            QVERIFY(SettingsStore::hasMaintenancePassword(db));
            QVERIFY(SettingsStore::resetSettingsPasswordAuthorized(db, QStringLiteral("maint-code")));
            QVERIFY(SettingsStore::verifySettingsPassword(db, QStringLiteral("123456")));
            QVERIFY(SettingsStore::resetSettingsPasswordAuthorized(db, QStringLiteral("123456"))); // 当前设置密码同样可授权
            QVERIFY(DBSchema::setConfig(db, QStringLiteral("security/maintenancePassword"), QStringLiteral("plain")));
            QVERIFY(!SettingsStore::verifyMaintenancePassword(db, QStringLiteral("plain"))); // 明文维护口令不被接受

            QVERIFY(!SettingsStore::saveRackWheelDistances(db, 51, {QStringLiteral("1")}));
            QVERIFY(!SettingsStore::saveRackWheelDistances(db, 4, {QStringLiteral("1"), QStringLiteral("-2")}));
            QVERIFY(!SettingsStore::saveRackWheelDistances(db, 4, {QStringLiteral("abc")}));
            QCOMPARE(SettingsStore::rackWheelDistances(db, 4), before); // 校验失败时不写入任何一项
            QVERIFY(SettingsStore::saveRackWheelDistances(db, 4, {QStringLiteral("120.5"), QStringLiteral("119")}));
            const QVariantList distances = SettingsStore::rackWheelDistances(db, 4);
            QCOMPARE(distances.size(), 8);
            QCOMPARE(distances.at(0).toString(), QStringLiteral("120.50"));
            QCOMPARE(distances.at(1).toString(), QStringLiteral("119.00"));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    void ingestCoordinatorBuildsCardsAndCachesImages()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto touch = [&](const QString &name) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::WriteOnly);
        };

        IngestCoordinator::PendingImageCache cache;
        const QDateTime now = QDateTime::currentDateTime();
        QVERIFY(touch(QStringLiteral("Cam01.PNG")));
        QVERIFY(touch(QStringLiteral("old.png")));
        cache.add(QStringLiteral("Cam01.PNG"), dir.filePath(QStringLiteral("Cam01.PNG")), now);
        cache.add(QStringLiteral("old.png"), dir.filePath(QStringLiteral("old.png")), now.addSecs(-IngestCoordinator::PendingImageCache::kMaxAgeSecs - 1));
        cache.add(QStringLiteral("gone.png"), dir.filePath(QStringLiteral("gone.png")), now);
        QCOMPARE(cache.size(), 3);
        QCOMPARE(cache.find(QStringLiteral("some/dir/cam01.png")), dir.filePath(QStringLiteral("Cam01.PNG")));
        QVERIFY(cache.find(QStringLiteral("gone.png")).isEmpty());
        cache.prune(now);
        QCOMPARE(cache.size(), 1); // 超时与已删除的文件被丢弃

        for (int i = 0; i < IngestCoordinator::PendingImageCache::kMaxEntries + 5; ++i) {
            const QString name = QStringLiteral("bulk_%1.png").arg(i);
            QVERIFY(touch(name));
            cache.add(name, dir.filePath(name), now.addMSecs(i));
        }
        cache.prune(now);
        QCOMPARE(cache.size(), IngestCoordinator::PendingImageCache::kMaxEntries);
        QVERIFY(cache.find(QStringLiteral("cam01.png")).isEmpty()); // 最早的条目先被淘汰
        QVERIFY(!cache.find(QStringLiteral("bulk_516.png")).isEmpty());

        ImageIngest::BatchData batch;
        batch.carrierId = 3;
        batch.batchId = QStringLiteral("b1");
        auto wheel = [](int wheelId, int cameraId, int result, const QString &image) {
            ImageIngest::WheelItem item;
            item.wheelId = wheelId;
            item.cameraId = cameraId;
            item.result = result;
            item.minValue = 120.0 + wheelId;
            item.maxValue = 130.0 + wheelId;
            item.imageName = image;
            return item;
        };
        batch.wheels = {wheel(1, 1, 1, QStringLiteral("cam01.png")), wheel(2, 1, 0, QStringLiteral("cam01.png")),
                        wheel(3, 2, 1, QStringLiteral("cam02.png")), wheel(4, 13, 0, QStringLiteral("x.png")),
                        wheel(9, 5, 1, QStringLiteral("cam05.png"))};
        QStringList located;
        const QVector<ImageItem> cards = IngestCoordinator::buildStationCards(batch, [&](const QString &name) {
            located << name;
            return name == QStringLiteral("cam02.png") ? dir.filePath(QStringLiteral("Cam01.PNG")) : QString();
        });
        QCOMPARE(cards.size(), 12);
        QCOMPARE(cards.at(0).result, 0);                 // 同一相机任一轮 NG 则整卡 NG
        QCOMPARE(cards.at(0).wheelId, 1);                // 卡片取该相机第一条轮数据
        // 走行轮（轮位 1～8）没有测量值：说明只写判定，测量项保持缺失（界面显示"—"）
        QCOMPARE(cards.at(0).wheelsInfo, QStringLiteral("轮位1/走行轮1: OK · 轮位2/走行轮2: NG"));
        QVERIFY(std::isnan(cards.at(0).min_value) && std::isnan(cards.at(0).max_value)
                && std::isnan(cards.at(0).dist_norm) && std::isnan(cards.at(0).deviation));
        QCOMPARE(cards.at(4).wheelsInfo, QStringLiteral("轮位9/驱动轮1: 129.0~139.0mm (OK)"));
        QCOMPARE(cards.at(4).min_value, 129.0);
        QVERIFY(cards.at(0).filePath.isEmpty());
        QCOMPARE(cards.at(1).result, 1);
        QCOMPARE(cards.at(1).filePath, dir.filePath(QStringLiteral("Cam01.PNG")));
        QCOMPARE(cards.at(11).serial, QStringLiteral("CAM 12"));
        QVERIFY(cards.at(11).wheelsInfo.isEmpty());
        QVERIFY(!located.contains(QStringLiteral("x.png"))); // 相机号越界的轮数据被忽略
    }
    void storageMonitorLevelsAndUsage()
    {
        using StorageMonitor::Level;
        QCOMPARE(StorageMonitor::levelFor(50.0, 10, 5, 2), Level::Ok);
        QCOMPARE(StorageMonitor::levelFor(9.9, 10, 5, 2), Level::Warn);
        QCOMPARE(StorageMonitor::levelFor(4.0, 10, 5, 2), Level::RejectUploads);
        QCOMPARE(StorageMonitor::levelFor(1.5, 10, 5, 2), Level::RejectData);
        QCOMPARE(StorageMonitor::levelFor(10.0, 10, 5, 2), Level::Ok); // 等于阈值不告警

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        // 尚不存在的子目录按其最近的已存在父目录所在分区计算
        const StorageMonitor::Usage usage = StorageMonitor::lowest({QString(), dir.filePath(QStringLiteral("not/yet/created"))});
        QVERIFY(usage.valid);
        QVERIFY(usage.totalBytes > 0);
        QVERIFY(usage.freePercent >= 0.0 && usage.freePercent <= 100.0);
        QVERIFY(!StorageMonitor::lowest({}).valid);
    }
    void networkAccessAllowListAndThrottle()
    {
        bool ok = false;
        QString error;
        QVERIFY(NetworkAccess::parseAllowList(QString(), ok, error).isEmpty());
        QVERIFY(ok);
        const auto list = NetworkAccess::parseAllowList(QStringLiteral("192.168.1.0/24, 10.0.0.5;::1"), ok, error);
        QVERIFY(ok);
        QCOMPARE(list.size(), 3);
        QVERIFY(NetworkAccess::isAllowed(QHostAddress(QStringLiteral("192.168.1.77")), list));
        QVERIFY(NetworkAccess::isAllowed(QHostAddress(QStringLiteral("::ffff:192.168.1.9")), list)); // IPv4 映射地址
        QVERIFY(NetworkAccess::isAllowed(QHostAddress(QStringLiteral("10.0.0.5")), list));
        QVERIFY(!NetworkAccess::isAllowed(QHostAddress(QStringLiteral("10.0.0.6")), list));
        QVERIFY(NetworkAccess::isAllowed(QHostAddress(QStringLiteral("10.0.0.6")), {})); // 空列表不限制
        NetworkAccess::parseAllowList(QStringLiteral("192.168.1.0/24,not-an-ip"), ok, error);
        QVERIFY(!ok);
        QVERIFY(error.contains(QStringLiteral("not-an-ip")));

        NetworkAccess::LoginThrottle throttle(3, 600, 900);
        const QDateTime t0 = QDateTime::fromString(QStringLiteral("2026-10-20T12:00:00"), Qt::ISODate);
        QVERIFY(!throttle.recordFailure(QStringLiteral("1.1.1.1"), t0));
        QVERIFY(!throttle.recordFailure(QStringLiteral("1.1.1.1"), t0.addSecs(10)));
        QVERIFY(throttle.recordFailure(QStringLiteral("1.1.1.1"), t0.addSecs(20)));     // 第 3 次封禁
        QVERIFY(throttle.isBanned(QStringLiteral("1.1.1.1"), t0.addSecs(30)));
        QVERIFY(!throttle.isBanned(QStringLiteral("2.2.2.2"), t0.addSecs(30)));
        QVERIFY(!throttle.isBanned(QStringLiteral("1.1.1.1"), t0.addSecs(20 + 901)));  // 封禁到期
        // 窗口外的失败重新计数
        QVERIFY(!throttle.recordFailure(QStringLiteral("3.3.3.3"), t0));
        QVERIFY(!throttle.recordFailure(QStringLiteral("3.3.3.3"), t0.addSecs(10)));
        QVERIFY(!throttle.recordFailure(QStringLiteral("3.3.3.3"), t0.addSecs(700)));
        QVERIFY(!throttle.isBanned(QStringLiteral("3.3.3.3"), t0.addSecs(700)));
    }

    void latestRoundImagesGroupsTwoTriggersPerRack()
    {
        QTemporaryDir imageDir;
        QVERIFY(imageDir.isValid());
        const QString connectionName = QStringLiteral("TestRoundImagesDb");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(QStringLiteral(":memory:"));
            QVERIFY(db.open());
            QVERIFY(DBSchema::ensureAllTables(db));

            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO record(createtime,carrier_id,camera_id,wheel_id,result,distance,imagename) "
                "VALUES(:time,:rack,:cam,:wheel,:result,:distance,:image)"));
            auto add = [&](const QString &time, int rack, int cam, int wheel, int result, const QString &image,
                           bool createFile) {
                if (createFile) {
                    QFile file(QDir(imageDir.path()).filePath(image));
                    if (!file.exists() && (!file.open(QIODevice::WriteOnly) || file.write("x") != 1)) return false;
                }
                insert.bindValue(QStringLiteral(":time"), time);
                insert.bindValue(QStringLiteral(":rack"), rack);
                insert.bindValue(QStringLiteral(":cam"), cam);
                insert.bindValue(QStringLiteral(":wheel"), wheel);
                insert.bindValue(QStringLiteral(":result"), result);
                insert.bindValue(QStringLiteral(":distance"), 120.0 + wheel);
                insert.bindValue(QStringLiteral(":image"), image);
                return insert.exec();
            };

            // 上一轮：12 个相机齐全，均不应出现在本轮
            for (int cam = 1; cam <= 12; ++cam)
                QVERIFY(add(QStringLiteral("2026-09-04 09:50:00"), 3, cam, cam, 1,
                            QStringLiteral("old_cam%1.png").arg(cam), true));
            // 本轮第一次触发：相机 1~6；相机 2 一张图覆盖轮 3（OK）和轮 4（NG）
            for (int cam = 1; cam <= 6; ++cam)
                QVERIFY(add(QStringLiteral("2026-09-04 10:00:00"), 3, cam, cam, 1,
                            QStringLiteral("r3_cam%1.png").arg(cam), true));
            QVERIFY(add(QStringLiteral("2026-09-04 10:00:00"), 3, 2, 12, 0, QStringLiteral("r3_cam2.png"), false));
            // 本轮第二次触发：相机 7~11，相机 7 的图片尚未到达，相机 12 未上报
            QVERIFY(add(QStringLiteral("2026-09-04 10:01:00"), 3, 7, 7, 1, QStringLiteral("r3_cam7.png"), false));
            for (int cam = 8; cam <= 11; ++cam)
                QVERIFY(add(QStringLiteral("2026-09-04 10:01:00"), 3, cam, cam, 1,
                            QStringLiteral("r3_cam%1.png").arg(cam), true));

            const QVariantList racks = SearchService::latestRoundImages(db, imageDir.path(), imageDir.path());
            QCOMPARE(racks.size(), 50);

            const QVariantMap rack3 = racks.at(2).toMap();
            QCOMPARE(rack3.value("rack").toInt(), 3);
            QCOMPARE(rack3.value("time").toString(), QStringLiteral("2026-09-04 10:01:00"));
            QCOMPARE(rack3.value("cameraCount").toInt(), 11);
            QCOMPARE(rack3.value("imageCount").toInt(), 10);
            QCOMPARE(rack3.value("ngCount").toInt(), 1);
            QCOMPARE(rack3.value("status").toString(), QStringLiteral("ng"));

            const QVariantList images = rack3.value("images").toList();
            QCOMPARE(images.size(), 12);
            const QVariantMap cam2 = images.at(1).toMap();
            QCOMPARE(cam2.value("cameraId").toInt(), 2);
            QCOMPARE(cam2.value("result").toInt(), 0);
            QCOMPARE(cam2.value("wheels").toStringList().size(), 2);
            QCOMPARE(cam2.value("wheelIds").toList(), QVariantList({2, 12}));
            QCOMPARE(cam2.value("wheels").toStringList(),
                     QStringList({QStringLiteral("轮位2/走行轮2 OK"),
                                  QStringLiteral("轮位12/驱动轮4 NG 132.0mm")}));
            QVERIFY(cam2.value("hasImage").toBool());
            QCOMPARE(cam2.value("time").toString(), QStringLiteral("2026-09-04 10:00:00"));
            QVERIFY(images.at(6).toMap().value("hasRecord").toBool());
            QVERIFY(!images.at(6).toMap().value("hasImage").toBool());
            QVERIFY(!images.at(11).toMap().value("hasRecord").toBool());
            QCOMPARE(images.at(0).toMap().value("fileName").toString(), QStringLiteral("r3_cam1.png"));

            const QVariantMap rack5 = racks.at(4).toMap();
            QCOMPARE(rack5.value("status").toString(), QStringLiteral("none"));
            QCOMPARE(rack5.value("images").toList().size(), 12);
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
};

QTEST_GUILESS_MAIN(CoreBoundaryTests)
#include "CoreBoundaryTests.moc"
