#pragma once
#include "hosts/kindle/google_drive/drive_client.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrlQuery>
#include <memory>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

namespace kobalt::test {
// A local stand-in for Google's sign-in and Drive v3 files endpoints. It
// checks the signature on every sign-in. Serve it from a thread that runs an
// event loop.
class FakeDrive final
{
public:
    struct Item
    {
        QString id, name, parent;
        QByteArray data;
        QString mime = QStringLiteral("application/epub+zip");
        QByteArray md5 = {};
    };

    struct Request
    {
        QByteArray method, path;
        QUrlQuery query;
        QHash<QByteArray, QByteArray> headers;
        QByteArray body;
    };

    static constexpr const char *folderMime = "application/vnd.google-apps.folder";
    static constexpr const char *rootId = "root-folder-0001";
    QVector<Item> items;
    QVector<Request> requests;
    int pageSize = 1000, tokenStatus = 200, rejectTokens = 0, issued = 0;
    bool folderShared = true;
    // Google hides items in a shared drive from requests that don't ask for them.
    bool sharedDrive = false;
    // The reason of a 403 answer to every request for files.
    QByteArray forbidden;
    // Hold downloads open, or close them after half of the body.
    bool stall = false;
    QString truncate, broken;
    // "same" or "foreign": where downloads redirect.
    QByteArray redirect;
    QJsonObject jwtHeader, jwtClaims;

    FakeDrive()
    {
        pkey.reset(EVP_RSA_gen(2048));
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (auto *socket = server.nextPendingConnection()) {
                auto buffer = std::make_shared<QByteArray>();
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buffer] {
                    *buffer += socket->readAll();
                    receive(*socket, *buffer);
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        server.listen(QHostAddress::LocalHost);
    }

    kindle::drive::Endpoints endpoints() const
    {
        return { QUrl(origin("127.0.0.1") + "/token"), QUrl(origin("127.0.0.1") + "/files") };
    }

    QByteArray pem() const
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
        PEM_write_bio_PrivateKey(bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
        char *data = nullptr;
        const auto size = BIO_get_mem_data(bio.get(), &data);
        return QByteArray(data, int(size));
    }

    QByteArray keyFile() const
    {
        return QJsonDocument(QJsonObject{ { "type", "service_account" },
                                          { "client_email", "books@example.invalid" },
                                          { "private_key", QString::fromLatin1(pem()) } })
                .toJson();
    }

    QByteArray folderFile() const
    {
        return QByteArray("https://drive.google.com/drive/folders/") + rootId
                + "?resourcekey=0-key&usp=sharing\n";
    }

    int count(const QByteArray &path) const
    {
        int result = 0;
        for (const auto &request : requests)
            result += request.path == path;
        return result;
    }

    int downloads() const
    {
        int result = 0;
        for (const auto &request : requests)
            result += request.query.queryItemValue("alt") == "media";
        return result;
    }

private:
    struct Free
    {
        void operator()(EVP_PKEY *key) const { EVP_PKEY_free(key); }
    };

    std::unique_ptr<EVP_PKEY, Free> pkey;
    QTcpServer server;

    QString origin(const char *host) const
    {
        return QStringLiteral("http://%1:%2").arg(host).arg(server.serverPort());
    }

    static void reply(QTcpSocket &socket, int status, const QByteArray &body,
                      const QByteArray &headers = {}, qint64 length = -1)
    {
        socket.write("HTTP/1.1 " + QByteArray::number(status) + " Status\r\nContent-Length: "
                     + QByteArray::number(length < 0 ? body.size() : length)
                     + "\r\nConnection: close\r\n" + headers + "\r\n" + body);
        socket.disconnectFromHost();
    }

    void receive(QTcpSocket &socket, QByteArray &buffer)
    {
        const int end = buffer.indexOf("\r\n\r\n");
        if (end < 0)
            return;
        Request request;
        const auto lines = buffer.left(end).split('\n');
        for (const auto &line : lines.mid(1)) {
            const int colon = line.indexOf(':');
            request.headers.insert(line.left(colon).trimmed().toLower(),
                                   line.mid(colon + 1).trimmed());
        }
        const int length = request.headers.value("content-length").toInt();
        if (buffer.size() < end + 4 + length)
            return;
        request.body = buffer.mid(end + 4, length);
        buffer.clear();
        const auto start = lines.first().split(' ');
        const auto url = QUrl::fromEncoded(start.value(1));
        request.method = start.value(0);
        request.path = url.path().toUtf8();
        request.query = QUrlQuery(url);
        requests.append(request);
        answer(socket, request);
    }

    void answer(QTcpSocket &socket, const Request &request)
    {
        if (request.path == "/token")
            return signIn(socket, request);
        if (request.path.startsWith("/raw/")) {
            // The signed download address must not receive the account's token.
            const bool leaked = request.headers.contains("authorization");
            return reply(socket, leaked ? 403 : 200,
                         leaked ? QByteArray() : find(request.path.mid(5))->data);
        }
        if (request.headers.value("authorization") != "Bearer token-" + QByteArray::number(issued)
            || rejectTokens > 0) {
            --rejectTokens;
            return reply(socket, 401, "{}");
        }
        if (!forbidden.isEmpty())
            return reply(socket, 403,
                         "{\"error\":{\"errors\":[{\"reason\":\"" + forbidden + "\"}]}}");
        const auto asks = [&](const char *name) {
            return request.query.queryItemValue(name) == "true";
        };
        if (request.path == "/files") {
            if (sharedDrive && !(asks("supportsAllDrives") && asks("includeItemsFromAllDrives")))
                return reply(socket, 200, "{\"files\":[]}");
            return list(socket, request.query);
        }
        if (sharedDrive && !asks("supportsAllDrives"))
            return reply(socket, 404, "{}");
        const auto id = request.path.mid(7);
        if (id == rootId)
            return folderShared
                    ? reply(socket, 200, QByteArray("{\"mimeType\":\"") + folderMime + "\"}")
                    : reply(socket, 404, "{}");
        const auto *item = find(id);
        if (!item || item->id == broken)
            return reply(socket, item ? 500 : 404, "{}");
        if (stall) {
            socket.write("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\npart");
            return;
        }
        if (!redirect.isEmpty())
            return reply(socket, 302, {},
                         "Location: "
                                 + origin(redirect == "same" ? "127.0.0.1" : "localhost").toUtf8()
                                 + "/raw/" + id + "\r\n");
        if (item->id == truncate)
            return reply(socket, 200, item->data.left(item->data.size() / 2), {},
                         item->data.size());
        reply(socket, 200, item->data);
    }

    const Item *find(const QString &id) const
    {
        for (const auto &item : items)
            if (item.id == id)
                return &item;
        return nullptr;
    }

    void signIn(QTcpSocket &socket, const Request &request)
    {
        const QUrlQuery form(QString::fromUtf8(request.body));
        const auto parts = form.queryItemValue("assertion").toLatin1().split('.');
        const auto decode = [&](int part) {
            return QByteArray::fromBase64(parts.value(part), QByteArray::Base64UrlEncoding);
        };
        jwtHeader = QJsonDocument::fromJson(decode(0)).object();
        jwtClaims = QJsonDocument::fromJson(decode(1)).object();
        const auto message = parts.value(0) + '.' + parts.value(1);
        const auto signature = decode(2);
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                        EVP_MD_CTX_free);
        const bool valid =
                EVP_DigestVerifyInit(context.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) == 1
                && EVP_DigestVerify(context.get(),
                                    reinterpret_cast<const uchar *>(signature.constData()),
                                    size_t(signature.size()),
                                    reinterpret_cast<const uchar *>(message.constData()),
                                    size_t(message.size()))
                        == 1;
        if (!valid || tokenStatus != 200)
            return reply(socket, valid ? tokenStatus : 400, "{\"error\":\"invalid_grant\"}");
        ++issued;
        reply(socket, 200,
              "{\"access_token\":\"token-" + QByteArray::number(issued)
                      + "\",\"expires_in\":3599}");
    }

    void list(QTcpSocket &socket, const QUrlQuery &query)
    {
        const auto search = query.queryItemValue("q", QUrl::FullyDecoded);
        const auto parent = search.section('\'', 1, 1);
        QVector<Item> children;
        for (const auto &item : items)
            if (item.parent == parent)
                children.append(item);
        const int first = query.queryItemValue("pageToken").toInt();
        QJsonArray files;
        for (int i = first; i < qMin(first + pageSize, int(children.size())); ++i) {
            const auto &item = children[i];
            QJsonObject file{ { "id", item.id }, { "name", item.name }, { "mimeType", item.mime } };
            if (!item.mime.startsWith("application/vnd.google-apps")) {
                file["size"] = QString::number(item.data.size());
                file["md5Checksum"] = QString::fromLatin1(
                        item.md5.isEmpty()
                                ? QCryptographicHash::hash(item.data, QCryptographicHash::Md5)
                                          .toHex()
                                : item.md5);
            }
            files.append(file);
        }
        QJsonObject body{ { "files", files } };
        if (first + pageSize < children.size())
            body["nextPageToken"] = QString::number(first + pageSize);
        reply(socket, 200, QJsonDocument(body).toJson());
    }
};
} // namespace kobalt::test
