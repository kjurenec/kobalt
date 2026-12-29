#include "drive_client.h"
#include "crypto.h"
#include "publication/book_provider.h"
#include "support/main_thread.h"
#include <QBuffer>
#include <QDateTime>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrlQuery>
#include <memory>
#include <utility>

namespace kobalt::kindle::drive {
namespace {
constexpr qint64 jsonLimit = 16 * 1024 * 1024;
const QString folderType = QStringLiteral("application/vnd.google-apps.folder");

QByteArray withoutMark(QByteArray text)
{
    return text.startsWith("\xEF\xBB\xBF") ? text.mid(3) : text;
}

// IDs go into a search expression and a path, so accept only Drive's alphabet.
bool validId(const QString &id)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[A-Za-z0-9_-]{10,}\\z"));
    return pattern.match(id).hasMatch();
}

QByteArray base64(const QByteArray &data)
{
    return data.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
}
} // namespace

std::optional<Key> parseKey(const QByteArray &json)
{
    const auto object = QJsonDocument::fromJson(withoutMark(json)).object();
    const Key key{ object.value("client_email").toString(),
                   object.value("private_key").toString().toLatin1() };
    if (object.value("type") != QStringLiteral("service_account") || key.email.isEmpty()
        || key.privateKey.isEmpty())
        return {};
    return key;
}

std::optional<Folder> parseFolder(const QByteArray &text)
{
    const auto value = QString::fromUtf8(withoutMark(text)).trimmed();
    if (validId(value))
        return Folder{ value, {} };
    const QUrl url(value);
    const auto parts = url.path().split('/');
    const Folder folder{ parts.value(parts.indexOf(QStringLiteral("folders")) + 1),
                         QUrlQuery(url).queryItemValue(QStringLiteral("resourcekey")) };
    if (url.host() != QStringLiteral("drive.google.com")
        || !parts.contains(QStringLiteral("folders")) || !validId(folder.id))
        return {};
    return folder;
}

QByteArray signRs256(const QByteArray &message, const QByteArray &pem)
{
    // Without a callback, OpenSSL asks for an encrypted key's password on the terminal.
    const auto noPassword = [](char *, int, int, void *) { return -1; };
    const std::unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_mem_buf(pem.constData(), int(pem.size())), BIO_free);
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
            input ? PEM_read_bio_PrivateKey(input.get(), nullptr, noPassword, nullptr) : nullptr,
            EVP_PKEY_free);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                          EVP_MD_CTX_free);
    const auto *bytes = reinterpret_cast<const unsigned char *>(message.constData());
    const auto length = size_t(message.size());
    size_t size = 0;
    QByteArray signature;
    if (key && context
        && EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1
        && EVP_DigestSign(context.get(), nullptr, &size, bytes, length) == 1) {
        signature.resize(qsizetype(size));
        if (EVP_DigestSign(context.get(), reinterpret_cast<unsigned char *>(signature.data()),
                           &size, bytes, length)
            == 1)
            signature.resize(qsizetype(size));
        else
            signature.clear();
    }
    // Qt's TLS code shares this thread's error queue.
    ERR_clear_error();
    return signature;
}

Client::Client(Key key, Folder folder, std::function<bool()> cancelled, Endpoints endpoints)
    : key(std::move(key)),
      folder(std::move(folder)),
      cancelled(cancelled ? std::move(cancelled) : [] { return false; }),
      endpoints(std::move(endpoints))
{
}

bool Client::trusted(const QUrl &url) const
{
    const auto host = url.host();
    if (url.scheme() == QStringLiteral("https")
        && (host.endsWith(QStringLiteral(".googleapis.com"))
            || host.endsWith(QStringLiteral(".googleusercontent.com"))))
        return true;
    return url.scheme() == endpoints.files.scheme()
            && url.authority() == endpoints.files.authority();
}

Client::Reply Client::send(QNetworkRequest request, QIODevice &output, qint64 limit,
                           const QByteArray *form)
{
    mainthread::blocking("Google Drive request");
    if (cancelled())
        return { Error::Cancelled, 0, {}, {} };
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    request.setTransferTimeout(30000);
    const std::unique_ptr<QNetworkReply> reply(form ? network.post(request, *form)
                                                    : network.get(request));
    // Let Qt queue several reads, as the updater does. A smaller buffer can
    // stall the end of a large HTTPS download.
    reply->setReadBufferSize(1024 * 1024);
    const auto status = [&] {
        return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    };
    bool stopped = false, rejected = false;
    QByteArray problem;
    const auto drain = [&] {
        while (!rejected && reply->bytesAvailable()) {
            const auto part = reply->read(65536);
            if (status() != 200) {
                problem += part.left(65536 - problem.size());
                continue;
            }
            limit -= part.size();
            rejected = part.isEmpty() || limit < 0 || output.write(part) != part.size();
        }
    };
    QEventLoop loop;
    QTimer interrupt;
    QObject::connect(&interrupt, &QTimer::timeout, &loop, [&] {
        if (cancelled()) {
            stopped = true;
            reply->abort();
        }
    });
    interrupt.start(250);
    QObject::connect(reply.get(), &QIODevice::readyRead, &loop, [&] {
        drain();
        if (rejected)
            reply->abort();
    });
    QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
    if (!reply->isFinished())
        loop.exec();
    drain();
    if (stopped)
        return { Error::Cancelled, 0, {}, {} };
    if (rejected)
        return { Error::Failed, 0, {}, {} };
    // No answer, or one that ended early.
    if (!status() || (status() == 200 && reply->error() != QNetworkReply::NoError))
        return { Error::Offline, 0, {}, {} };
    return { Error::None, status(),
             reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl(), problem };
}

Error Client::signIn()
{
    if (!token.isEmpty())
        return Error::None;
    const auto now = QDateTime::currentSecsSinceEpoch();
    const auto json = [](const QJsonObject &object) {
        return base64(QJsonDocument(object).toJson(QJsonDocument::Compact));
    };
    const auto message = json({ { "alg", "RS256" }, { "typ", "JWT" } }) + '.'
            + json({ { "iss", key.email },
                     { "scope", "https://www.googleapis.com/auth/drive.readonly" },
                     { "aud", endpoints.token.toString() },
                     { "iat", now },
                     { "exp", now + 3600 } });
    const auto signature = signRs256(message, key.privateKey);
    if (signature.isEmpty())
        return Error::KeyRejected;
    const QByteArray form = "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer"
                            "&assertion="
            + message + '.' + base64(signature);
    QNetworkRequest request(endpoints.token);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
    QBuffer body;
    body.open(QIODevice::WriteOnly);
    const auto reply = send(request, body, jsonLimit, &form);
    if (reply.error != Error::None)
        return reply.error;
    if (reply.status == 400 || reply.status == 401)
        return Error::KeyRejected;
    token = QJsonDocument::fromJson(body.data())
                    .object()
                    .value("access_token")
                    .toString()
                    .toLatin1();
    return token.isEmpty() ? Error::Failed : Error::None;
}

Error Client::get(const QUrl &url, QIODevice &output, qint64 limit)
{
    bool renewed = false;
    while (true) {
        if (const auto error = signIn(); error != Error::None)
            return error;
        QNetworkRequest request(url);
        request.setRawHeader("Authorization", "Bearer " + token);
        if (!folder.resourceKey.isEmpty())
            request.setRawHeader("X-Goog-Drive-Resource-Keys",
                                 (folder.id + '/' + folder.resourceKey).toLatin1());
        auto reply = send(request, output, limit);
        // A download can move to another address. That address is already
        // signed, so it never receives the token.
        for (int hops = 0; reply.error == Error::None && !reply.redirect.isEmpty(); ++hops) {
            const auto target = request.url().resolved(reply.redirect);
            if (hops == 3 || !trusted(target))
                return Error::Failed;
            request = QNetworkRequest(target);
            reply = send(request, output, limit);
        }
        if (reply.error != Error::None)
            return reply.error;
        if (reply.status == 401) {
            token.clear();
            if (std::exchange(renewed, true))
                return Error::KeyRejected;
            continue;
        }
        // Signing in works even if the project never enabled the Drive API.
        if (reply.status == 403
            && (reply.problem.contains("accessNotConfigured")
                || reply.problem.contains("SERVICE_DISABLED")))
            return Error::ApiDisabled;
        if (reply.status == 404)
            return Error::FolderNotShared;
        return reply.status == 200 ? Error::None : Error::Failed;
    }
}

Error Client::getJson(const QUrl &url, QJsonObject &object)
{
    QBuffer body;
    body.open(QIODevice::WriteOnly);
    if (const auto error = get(url, body, jsonLimit); error != Error::None)
        return error;
    object = QJsonDocument::fromJson(body.data()).object();
    return object.isEmpty() ? Error::Failed : Error::None;
}

Error Client::list(QVector<File> &files)
{
    files.clear();
    // Drive answers a search in a folder it cannot open with an empty list.
    // Ask for the folder itself first to tell the two apart.
    QUrl about(endpoints.files.toString() + '/' + folder.id);
    // Without supportsAllDrives, a folder in a shared drive looks missing.
    about.setQuery(QStringLiteral("fields=mimeType&supportsAllDrives=true"));
    QJsonObject object;
    if (const auto error = getJson(about, object); error != Error::None)
        return error;
    if (object.value("mimeType") != folderType)
        return Error::FolderNotShared;
    QVector<QPair<QString, QString>> folders{ { folder.id, {} } };
    QSet<QString> seen{ folder.id };
    for (int i = 0; i < folders.size(); ++i) {
        const auto [parent, path] = folders.at(i);
        QString page;
        do {
            QUrlQuery query;
            query.addQueryItem("q", '\'' + parent + "' in parents and trashed = false");
            query.addQueryItem("fields", "nextPageToken,files(id,name,mimeType,size,md5Checksum)");
            query.addQueryItem("pageSize", "1000");
            query.addQueryItem("supportsAllDrives", "true");
            query.addQueryItem("includeItemsFromAllDrives", "true");
            if (!page.isEmpty())
                query.addQueryItem("pageToken", QString::fromLatin1(QUrl::toPercentEncoding(page)));
            QUrl url = endpoints.files;
            url.setQuery(query);
            if (const auto error = getJson(url, object); error != Error::None)
                return error;
            for (const auto &value : object.value("files").toArray()) {
                const auto item = value.toObject();
                const auto id = item.value("id").toString();
                const auto name = path + item.value("name").toString().replace('/', '_');
                const auto size = item.value("size").toString().toLongLong();
                if (!validId(id) || seen.contains(id))
                    continue;
                if (item.value("mimeType") == folderType)
                    folders.append({ id, name + '/' });
                // Google's own documents have no size and nothing to download.
                else if (size > 0 && BookProviders::builtIn().resolve({ name }))
                    files.append({ id, name, size,
                                   item.value("md5Checksum").toString().toLatin1().toLower() });
                seen.insert(id);
            }
            page = object.value("nextPageToken").toString();
        } while (!page.isEmpty());
    }
    return Error::None;
}

Error Client::download(const File &file, QIODevice &output)
{
    QUrl url(endpoints.files.toString() + '/' + file.id);
    url.setQuery(QStringLiteral("alt=media&supportsAllDrives=true"));
    const auto error = get(url, output, file.size);
    // Only this book is gone. The folder was open a moment ago.
    return error == Error::FolderNotShared ? Error::Failed : error;
}
} // namespace kobalt::kindle::drive
