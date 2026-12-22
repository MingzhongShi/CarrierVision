#include "common/AgcUtils.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QCryptographicHash>
#include <QRandomGenerator>

namespace AgcUtils {

QStringList splitSerials(const QString &rawText)
{
    QString normalized = rawText.trimmed();
    normalized.replace(u'，', u',');
    normalized.replace(u'；', u';');
    normalized.replace(u'｜', u'|');

    const QStringList rawParts = normalized.split(QRegularExpression(R"([\s,;|]+)"), Qt::SkipEmptyParts);
    QStringList result;
    QSet<QString> seen;

    for (const QString &part : rawParts) {
        const QString token = part.trimmed();
        if (token.isEmpty() || seen.contains(token)) {
            continue;
        }

        seen.insert(token);
        result.append(token);
    }

    return result;
}

QString normalizedPath(const QString &path)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    return QDir::cleanPath(QFileInfo(trimmed).absoluteFilePath());
}

QString toImageRootRelative(const QString &path, const QString &root)
{
    if (path.isEmpty() || root.trimmed().isEmpty()) return path;
    const QString file = QDir::cleanPath(QDir::fromNativeSeparators(path));
    QString base = QDir::cleanPath(QDir::fromNativeSeparators(root.trimmed()));
    if (!QDir::isAbsolutePath(file) || !QDir::isAbsolutePath(base)) return path;
    if (!base.endsWith(u'/')) base += u'/';
#ifdef Q_OS_WIN
    constexpr Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
    constexpr Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
    if (file.size() <= base.size() || !file.startsWith(base, cs)) return path;
    const QString relative = file.mid(base.size());
    if (relative == QLatin1String("..") || relative.startsWith(QLatin1String("../"))) return path;
    return relative;
}

QString defaultImageRelativePath(const QString &createTime, const QString &imageName)
{
    const QString day = createTime.left(10);
    if (day.size() != 10 || day.at(4) != u'-' || day.at(7) != u'-' || imageName.isEmpty()) return {};
    return day + u'/' + imageName;
}

QString imagePathFromRecord(const QString &stored, const QString &root)
{
    const QString trimmed = stored.trimmed();
    if (trimmed.isEmpty()) return {};
    const QString path = QDir::fromNativeSeparators(trimmed);
    if (QDir::isAbsolutePath(path)) return QDir::cleanPath(path);
    if (root.trimmed().isEmpty()) return {};
    return QDir::cleanPath(QDir(root.trimmed()).filePath(path));
}

QString resolveAppPath(const QString &path)
{
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return {};
    if (QDir::isAbsolutePath(trimmed)) return QDir::cleanPath(trimmed);
    return QDir::cleanPath(QDir(QCoreApplication::applicationDirPath()).filePath(trimmed));
}

QString toAppRelativePath(const QString &path)
{
    const QString absolute = resolveAppPath(path);
    if (absolute.isEmpty()) return {};
    const QString appDir = QDir::cleanPath(QCoreApplication::applicationDirPath());
    const QString relative = QDir(appDir).relativeFilePath(absolute);
    if (relative.isEmpty() || relative == QStringLiteral(".") || relative.startsWith(QStringLiteral(".."))
        || QDir::isAbsolutePath(relative)) {
        return absolute;
    }
    return relative;
}

QString formatDateTime(const QDateTime &dateTime)
{
    if (!dateTime.isValid()) {
        return QStringLiteral("--");
    }

    return dateTime.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

bool wholeDayRange(const QString &startText, const QString &endText, QString &startDay, QString &endDay)
{
    startDay.clear();
    endDay.clear();
    if (!startText.trimmed().isEmpty()) {
        const QDateTime start = parseFlexibleDateTime(startText, false);
        if (!start.isValid() || start.time() != QTime(0, 0, 0)) return false;
        startDay = start.date().toString(QStringLiteral("yyyy-MM-dd"));
    }
    if (!endText.trimmed().isEmpty()) {
        const QDateTime end = parseFlexibleDateTime(endText, true);
        if (!end.isValid() || end.time() != QTime(23, 59, 59)) return false;
        endDay = end.date().toString(QStringLiteral("yyyy-MM-dd"));
    }
    return true;
}

QDateTime parseFlexibleDateTime(const QString &text, bool endOfDay)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    const QList<QString> dateTimeFormats = {
        QStringLiteral("yyyy-MM-dd HH:mm:ss"),
        QStringLiteral("yyyy/MM/dd HH:mm:ss"),
        QStringLiteral("yyyy-MM-dd HH:mm"),
        QStringLiteral("yyyy/MM/dd HH:mm"),
        QStringLiteral("yyyyMMddHHmmss")
    };

    for (const QString &format : dateTimeFormats) {
        const QDateTime value = QDateTime::fromString(trimmed, format);
        if (value.isValid()) {
            return value;
        }
    }

    const QList<QString> dateFormats = {
        QStringLiteral("yyyy-MM-dd"),
        QStringLiteral("yyyy/MM/dd"),
        QStringLiteral("yyyyMMdd")
    };

    for (const QString &format : dateFormats) {
        const QDate date = QDate::fromString(trimmed, format);
        if (!date.isValid()) {
            continue;
        }

        return QDateTime(
            date,
            endOfDay ? QTime(23, 59, 59) : QTime(0, 0, 0));
    }

    QDateTime value = QDateTime::fromString(trimmed, Qt::ISODateWithMs);
    if (!value.isValid()) {
        value = QDateTime::fromString(trimmed, Qt::ISODate);
    }

    return value;
}

bool isImageFile(const QString &fileName)
{
    const QString suffix = QFileInfo(fileName).suffix().toLower();
    static const QSet<QString> supported = {
        QStringLiteral("bmp"),
        QStringLiteral("jpeg"),
        QStringLiteral("jpg"),
        QStringLiteral("png"),
        QStringLiteral("tif"),
        QStringLiteral("tiff"),
        QStringLiteral("webp")
    };

    return supported.contains(suffix);
}

QString makeBatchId(int roundNumber, const QDateTime &receivedAt)
{
    return QStringLiteral("R%1_%2")
        .arg(roundNumber, 4, 10, QChar(u'0'))
        .arg(receivedAt.toString(QStringLiteral("yyyyMMdd_HHmmss_zzz")));
}

QString safeNamePart(const QString &input)
{
    QString cleaned = input.trimmed();
    cleaned.replace(QRegularExpression(QStringLiteral(R"([^A-Za-z0-9_.-]+)")), QStringLiteral("_"));
    cleaned.remove(QRegularExpression(QStringLiteral(R"(^_+|_+$)")));

    if (cleaned.isEmpty()) {
        cleaned = QStringLiteral("image");
    }

    return cleaned;
}

QString encodePassword(const QString &password)
{
    QByteArray salt(16, Qt::Uninitialized);
    for (char &byte : salt) byte = static_cast<char>(QRandomGenerator::global()->generate() & 0xff);
    QByteArray digest = password.toUtf8();
    for (int i = 0; i < 20'000; ++i) {
        digest = QCryptographicHash::hash(salt + digest, QCryptographicHash::Sha256);
    }
    return QStringLiteral("sha256$%1$%2")
        .arg(QString::fromLatin1(salt.toHex()), QString::fromLatin1(digest.toHex()));
}

bool verifyEncodedPassword(const QString &password, const QString &stored)
{
    if (!stored.startsWith(QStringLiteral("sha256$"))) return password == stored;
    const QStringList fields = stored.split(u'$');
    if (fields.size() != 3) return false;
    const QByteArray salt = QByteArray::fromHex(fields.at(1).toLatin1());
    QByteArray digest = password.toUtf8();
    for (int i = 0; i < 20'000; ++i) {
        digest = QCryptographicHash::hash(salt + digest, QCryptographicHash::Sha256);
    }
    return QString::fromLatin1(digest.toHex()) == fields.at(2);
}

} // namespace AgcUtils
