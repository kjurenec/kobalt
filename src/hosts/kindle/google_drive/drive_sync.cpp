#include "drive_sync.h"
#include "support/main_thread.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QStorageInfo>
#include <dirent.h>
#include <memory>
#include <unistd.h>

namespace kobalt::kindle::drive {
namespace {
constexpr qint64 reservedSpace = 100 * 1024 * 1024;
constexpr int nameLimit = 200;

QString safeName(QString name)
{
    for (auto &c : name)
        if (c < QChar(0x20) || c == QChar(0x7f) || QStringLiteral("\\/:*?\"<>|").contains(c))
            c = '_';
    const auto edge = [](QChar c) { return c == '.' || c.isSpace(); };
    while (!name.isEmpty() && edge(name.front()))
        name.remove(0, 1);
    while (!name.isEmpty() && edge(name.back()))
        name.chop(1);
    if (name.toUtf8().size() <= nameLimit)
        return name;
    const auto extension = QFileInfo(name).suffix().left(16);
    const auto suffix = extension.isEmpty() ? QString() : '.' + extension;
    name.chop(suffix.size());
    while (name.toUtf8().size() + suffix.toUtf8().size() > nameLimit
           || name.back().isHighSurrogate())
        name.chop(1);
    name += suffix;
    while (edge(name.back()))
        name.chop(1);
    return name;
}

// The Drive files that were already handled, with the path each one got.
// A file stays here after its book is deleted from the Kindle.
class Record
{
public:
    explicit Record(QString path) : path(std::move(path)) { }

    bool load()
    {
        QFile file(path);
        if (!file.exists())
            return true;
        if (!file.open(QIODevice::ReadOnly))
            return false;
        const auto object = QJsonDocument::fromJson(file.readAll()).object();
        if (object.value("version").toInt() != 1 || !object.value("files").isObject())
            return false;
        files = object.value("files").toObject();
        for (const auto &value : std::as_const(files))
            paths.insert(value.toString().toLower());
        return true;
    }

    bool add(const QString &id, const QString &local)
    {
        files[id] = local;
        paths.insert(local.toLower());
        QSaveFile file(path);
        const auto json = QJsonDocument(QJsonObject{ { "version", 1 }, { "files", files } })
                                  .toJson(QJsonDocument::Compact);
        return QDir().mkpath(QFileInfo(path).path()) && file.open(QIODevice::WriteOnly)
                && file.write(json) == json.size() && file.commit();
    }

    bool contains(const QString &id) const { return files.contains(id); }

    bool owns(const QString &local) const { return paths.contains(local.toLower()); }

private:
    const QString path;
    QJsonObject files;
    QSet<QString> paths;
};

QString numbered(const QString &path, int number)
{
    if (number == 1)
        return path;
    const int dot = path.lastIndexOf('.');
    return path.left(dot) + QStringLiteral(" (%1)").arg(number) + path.mid(dot);
}

// Checks the finished file on storage before it can appear in the Library.
bool complete(QFile &part, const File &file)
{
    if (!part.flush() || ::fsync(part.handle()) != 0 || part.size() != file.size || !part.seek(0))
        return false;
    QCryptographicHash hash(QCryptographicHash::Md5);
    return file.md5.isEmpty() || (hash.addData(&part) && hash.result().toHex() == file.md5);
}

// Without this, power loss can keep the record of a book but lose its name.
void syncDirectory(const QString &path)
{
    const std::unique_ptr<DIR, int (*)(DIR *)> directory(
            ::opendir(QFile::encodeName(path).constData()), ::closedir);
    if (!directory || ::fsync(::dirfd(directory.get())) != 0)
        qWarning("Google Drive: cannot sync the books folder");
}

// Only one download runs at a time, so an unfinished one always has this name.
QString partialPath(const QString &root)
{
    return root + "/.kobalt-import.part";
}

Error fetch(Client &client, const File &file, const QString &root, const QString &local)
{
    const auto destination = root + '/' + local;
    const auto directory = QFileInfo(destination).path();
    if (!QDir().mkpath(directory))
        return Error::Failed;
    QFile part(partialPath(root));
    if (!part.open(QIODevice::ReadWrite | QIODevice::NewOnly))
        return Error::Failed;
    auto error = client.download(file, part);
    if (error == Error::Failed && part.error() == QFileDevice::ResourceError)
        error = Error::StorageFull;
    if (error == Error::None && !complete(part, file))
        error = Error::Failed;
    part.close();
    // Renaming never replaces a file that appeared in the meantime.
    if (error == Error::None && !part.rename(destination))
        error = Error::Failed;
    if (error != Error::None)
        part.remove();
    else
        syncDirectory(directory);
    return error;
}
} // namespace

QString safePath(const QString &drivePath)
{
    QStringList names;
    for (const auto &part : drivePath.split('/')) {
        const auto name = safeName(part);
        if (!name.isEmpty())
            names.append(name);
    }
    // A book called only ".epub" would otherwise lose its extension.
    if (!names.isEmpty() && !names.last().contains('.'))
        names.last().prepend("_.");
    return names.join('/');
}

Result sync(Client &client, const Options &options)
{
    mainthread::blocking("Google Drive sync");
    Result result;
    Record record(options.record);
    if (!record.load()) {
        result.error = Error::RecordDamaged;
        return result;
    }
    QVector<File> files;
    result.error = client.list(files);
    if (result.error != Error::None)
        return result;
    result.found = int(files.size());
    // Power can fail before a partial file is removed.
    QFile::remove(partialPath(options.root));
    for (const auto &file : files) {
        if (record.contains(file.id))
            continue;
        if (client.isCancelled()) {
            result.error = Error::Cancelled;
            return result;
        }
        const auto path = safePath(file.path);
        QString local;
        bool existing = false;
        for (int number = 1; local.isEmpty(); ++number) {
            const auto candidate = numbered(path, number);
            const QFileInfo info(options.root + '/' + candidate);
            // The user may have copied this book over USB before.
            existing = number == 1 && info.isFile() && info.size() == file.size
                    && !record.owns(candidate);
            if (existing || !info.exists())
                local = candidate;
        }
        if (!existing) {
            if (options.paused && options.paused()) {
                result.paused = true;
                return result;
            }
            const auto available = options.bytesAvailable
                    ? options.bytesAvailable()
                    : QStorageInfo(QFileInfo(options.root).path()).bytesAvailable();
            const auto error = available < file.size + reservedSpace
                    ? Error::StorageFull
                    : fetch(client, file, options.root, local);
            if (error == Error::Failed) {
                ++result.failed;
                continue;
            }
            if (error != Error::None) {
                result.error = error;
                return result;
            }
            ++result.added;
        }
        if (!record.add(file.id, local)) {
            result.error = Error::Failed;
            return result;
        }
    }
    return result;
}
} // namespace kobalt::kindle::drive
