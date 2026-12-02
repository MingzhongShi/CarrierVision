#pragma once

#include <QMap>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

// 持久化配置：FTP 账户/目录/端口与相机槽位映射、设置页密码、载具标准轮距、报警处置人员。
// 无状态，调用方提供当前线程可用的数据库连接并负责加锁。
namespace SettingsStore {

constexpr int kMaxFtpUsers = 32;
constexpr int kSlotCount = 12;
constexpr int kMaxSlotTarget = 14;
constexpr int kMaxAlertHandlers = 64;
constexpr int kMaxAlertHandlerNameLength = 32;

struct FtpSettings {
    QMap<QString, QString> users;   // 用户名 -> 密码哈希
    QString root;                   // 图像存储目录（FTP 上传目录）配置原值；相对路径相对程序目录，不安全时为空
    int port = 21;
    QVector<int> slotMapping;       // kSlotCount 项，取值 1..kMaxSlotTarget
};

// 读取 FTP 配置；defaultPort 用于库中端口缺失或越界时。会把历史的 archive 根目录迁移为 images。
FtpSettings loadFtpSettings(QSqlDatabase &db, int defaultPort);
// 在一个事务中保存端口、根目录、账户与槽位映射；失败时回滚并给出原因
bool saveFtpSettings(QSqlDatabase &db, const FtpSettings &settings, QString &error);
QVector<int> defaultSlotMapping();

bool verifySettingsPassword(QSqlDatabase &db, const QString &password);
// 新密码至少 6 位且当前密码正确才写入
bool changeSettingsPassword(QSqlDatabase &db, const QString &currentPassword, const QString &newPassword);
bool resetSettingsPassword(QSqlDatabase &db);

// 维护口令：独立于设置密码，用于忘记设置密码时授权重置。默认未设置，未设置时校验总是失败。
bool hasMaintenancePassword(QSqlDatabase &db);
bool verifyMaintenancePassword(QSqlDatabase &db, const QString &password);
// 需当前设置密码正确；新口令至少 6 位，且不能与设置密码相同（否则失去独立恢复的意义）
bool setMaintenancePassword(QSqlDatabase &db, const QString &currentSettingsPassword, const QString &newPassword);
// 当前设置密码或维护口令任一正确时，才将设置密码重置为默认
bool resetSettingsPasswordAuthorized(QSqlDatabase &db, const QString &password);

// 架号 1..50 的 8 个驱动轮（轮位 9..16）标准轮距（字符串，两位小数），缺失为 "0"；下标 0..7 对应驱动轮 1..8
QVariantList rackWheelDistances(QSqlDatabase &db, int rackNumber);
// 全部为非负数字时才在一个事务中写入
bool saveRackWheelDistances(QSqlDatabase &db, int rackNumber, const QVariantList &distances);

// 报警处置人员名单：按添加顺序保存在 system_config（alert/handlers，JSON 数组）。
// 姓名折叠空白并限长，空名与重复名（不区分大小写）被丢弃，最多 kMaxAlertHandlers 人。
QString normalizeAlertHandlerName(const QString &name);
QStringList normalizeAlertHandlers(const QStringList &names);
QStringList loadAlertHandlers(QSqlDatabase &db);
bool saveAlertHandlers(QSqlDatabase &db, const QStringList &names);

// 偏差矩阵的显示阈值（mm），只影响偏差矩阵页的底色，不参与 OK/NG 判定；文字统一为黑色。
// 偏差 > red 为红色底；偏差 < blue 为蓝色底；blue <= 偏差 < yellow 为黄色底；其余不着色。
// 保存在 system_config：deviation/redThreshold（新增）、deviation/warnThreshold（黄色，沿用旧键）、
// deviation/dangerThreshold（蓝色，沿用旧版"红色"键，"低于该值"的含义不变）。
struct DeviationThresholds {
    double red = 10.0;
    double yellow = -10.0;
    double blue = -20.0;
};
constexpr double kDeviationThresholdLimit = 1000.0;
// 三个值都有限、在 ±kDeviationThresholdLimit 内，red 为正，且 blue < yellow < red 时有效
bool validDeviationThresholds(double red, double yellow, double blue);
// 库中无效时返回默认值（10 / -10 / -20）；缺失的键取默认值（旧库只有黄/红两个键时红色上限取 10）
DeviationThresholds loadDeviationThresholds(QSqlDatabase &db);
bool saveDeviationThresholds(QSqlDatabase &db, double red, double yellow, double blue);
// 单元格着色等级："red" / "yellow" / "blue" / "normal"（不着色）；非有限值返回 "none"
QString deviationLevel(double deviation, const DeviationThresholds &thresholds);

} // namespace SettingsStore
