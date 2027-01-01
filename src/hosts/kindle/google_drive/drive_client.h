#pragma once
#include <QByteArray>
#include <QIODevice>
#include <QNetworkAccessManager>
#include <QString>
#include <QUrl>
#include <QVector>
#include <functional>
#include <optional>

// Reads one shared Google Drive folder with a service account. It never
// writes to Drive.
namespace kobalt::kindle::drive {
enum class Error {
    None,
    SetupInvalid,
    Offline,
    KeyRejected,
    FolderNotShared,
    ApiDisabled,
    StorageFull,
    RecordDamaged,
    Cancelled,
    Failed
};

struct Key
{
    QString email;
    QByteArray privateKey;
};

struct Folder
{
    QString id, resourceKey;
};

struct File
{
    QString id;
    // Raw Drive names joined by '/'. They are not safe local names.
    QString path;
    qint64 size = 0;
    QByteArray md5;
};

struct Endpoints
{
    QUrl token{ QStringLiteral("https://oauth2.googleapis.com/token") };
    QUrl files{ QStringLiteral("https://www.googleapis.com/drive/v3/files") };
};

std::optional<Key> parseKey(const QByteArray &json);
// Accepts the link that Drive copies, or only the folder ID.
std::optional<Folder> parseFolder(const QByteArray &text);
// Empty if the key cannot sign.
QByteArray signRs256(const QByteArray &message, const QByteArray &pem);

// Every request waits for its reply. Create and use a client on one worker.
class Client final
{
public:
    Client(Key key, Folder folder, std::function<bool()> cancelled, Endpoints endpoints = {});
    // Finds the books in the folder and its subfolders.
    Error list(QVector<File> &files);
    // The caller checks the size and checksum of what arrived.
    Error download(const File &file, QIODevice &output);

    bool isCancelled() const { return cancelled(); }

private:
    struct Reply
    {
        Error error = Error::None;
        int status = 0;
        QUrl redirect;
        // Google's explanation when the status is not 200.
        QByteArray problem;
    };

    Reply send(QNetworkRequest request, QIODevice &output, qint64 limit,
               const QByteArray *form = nullptr);
    Error signIn();
    Error get(const QUrl &url, QIODevice &output, qint64 limit);
    Error getJson(const QUrl &url, QJsonObject &object);
    bool trusted(const QUrl &url) const;

    const Key key;
    const Folder folder;
    const std::function<bool()> cancelled;
    const Endpoints endpoints;
    QByteArray token;
    QNetworkAccessManager network;
};
} // namespace kobalt::kindle::drive
