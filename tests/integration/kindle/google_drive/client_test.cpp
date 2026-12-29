#include "fake_drive.h"
#include <openssl/err.h>
// Keep this after OpenSSL's headers, to compare the declarations.
#include "hosts/kindle/google_drive/crypto.h"
#include <QBuffer>
#include <QElapsedTimer>
#include <QTest>

using namespace kobalt;
using namespace kobalt::kindle;
using test::FakeDrive;

class DriveClientTests final : public QObject
{
    Q_OBJECT
private:
    static drive::Client client(const FakeDrive &fake, std::function<bool()> cancelled = {})
    {
        return drive::Client(*drive::parseKey(fake.keyFile()),
                             *drive::parseFolder(fake.folderFile()), std::move(cancelled),
                             fake.endpoints());
    }

    static drive::Error download(drive::Client &client, const QString &id, QByteArray &data)
    {
        QBuffer output(&data);
        output.open(QIODevice::WriteOnly);
        return client.download({ id, id, 5, {} }, output);
    }

private slots:

    // The setup file may hold a copied link or only an ID, from any editor.
    void parsesFolder()
    {
        const auto shared = drive::parseFolder(
                "https://drive.google.com/drive/folders/0Babc_def-123456?resourcekey=0-X_y&usp=sharing");
        QVERIFY(shared);
        QCOMPARE(shared->id, "0Babc_def-123456");
        QCOMPARE(shared->resourceKey, "0-X_y");
        const auto edited = drive::parseFolder(
                "\xEF\xBB\xBFhttps://drive.google.com/drive/u/1/folders/0Babc_def-123456 \r\n");
        QVERIFY(edited);
        QCOMPARE(edited->id, "0Babc_def-123456");
        QVERIFY(edited->resourceKey.isEmpty());
        const auto bare = drive::parseFolder("0Babc_def-123456\n");
        QVERIFY(bare);
        QCOMPARE(bare->id, "0Babc_def-123456");
        for (const char *bad :
             { "", "https://example.com/x", "https://drive.google.com/drive", "0Babc' or name = 'x",
               "https://example.com/drive/folders/0Babc_def-123456" })
            QVERIFY2(!drive::parseFolder(bad), bad);
    }

    // Only a service account key works, also after an editor added a BOM.
    void parsesKey()
    {
        const FakeDrive fake;
        const auto key = drive::parseKey("\xEF\xBB\xBF" + fake.keyFile().replace("\n", "\r\n"));
        QVERIFY(key);
        QCOMPARE(key->email, "books@example.invalid");
        QCOMPARE(key->privateKey, fake.pem());
        QVERIFY(!drive::parseKey(R"({"installed":{"client_id":"x"}})"));
        QVERIFY(!drive::parseKey("not json"));
        QVERIFY(drive::signRs256("message", "not a key").isEmpty());
    }

    // Sign-in follows Google's service account flow and reuses its token.
    void signsIn()
    {
        FakeDrive fake;
        auto drive = client(fake);
        QVector<drive::File> files;
        QCOMPARE(drive.list(files), drive::Error::None);
        QCOMPARE(drive.list(files), drive::Error::None);
        QCOMPARE(fake.count("/token"), 1);
        QCOMPARE(fake.jwtHeader.value("alg").toString(), "RS256");
        QCOMPARE(fake.jwtClaims.value("iss").toString(), "books@example.invalid");
        QCOMPARE(fake.jwtClaims.value("scope").toString(),
                 "https://www.googleapis.com/auth/drive.readonly");
        QCOMPARE(fake.jwtClaims.value("aud").toString(), fake.endpoints().token.toString());
        QCOMPARE(fake.jwtClaims.value("exp").toInteger() - fake.jwtClaims.value("iat").toInteger(),
                 3600);
        for (const auto &request : fake.requests)
            QCOMPARE(request.method, request.path == "/token" ? "POST" : "GET");
        QCOMPARE(fake.requests.last().headers.value("x-goog-drive-resource-keys"),
                 QByteArray(FakeDrive::rootId) + "/0-key");
    }

    // Listing follows pages and subfolders, and leaves out what Kobalt cannot read.
    void listsPagesAndSubfolders()
    {
        FakeDrive fake;
        const QString root = FakeDrive::rootId, folder = FakeDrive::folderMime;
        fake.pageSize = 2;
        fake.items = {
            // Drive allows a slash in a name.
            { "book-id-0000001", "A/C.epub", root, "12345" },
            { "scan-id-0000001", "Scan.pdf", root, "12345", "application/pdf" },
            { "docs-id-0000001", "Doc.epub", root, {}, "application/vnd.google-apps.document" },
            { "link-id-0000001", "Link.epub", root, {}, "application/vnd.google-apps.shortcut" },
            { "none-id-0000001", "Empty.epub", root, "" },
            { "note-id-0000001", "Notes.MD", root, "text", "text/markdown" },
            { "subs-id-0000001", "Sub", root, {}, folder },
            { "book-id-0000002", "B.epub", "subs-id-0000001", "1234567" },
            // Drive no longer allows cycles, but a listing must still end.
            { "subs-id-0000001", "Again", "subs-id-0000001", {}, folder },
        };
        auto drive = client(fake);
        QVector<drive::File> files;
        QCOMPARE(drive.list(files), drive::Error::None);
        QStringList paths;
        for (const auto &file : files)
            paths.append(file.path);
        QCOMPARE(paths, QStringList({ "A_C.epub", "Notes.MD", "Sub/B.epub" }));
        QCOMPARE(files[2].size, 7);
        QCOMPARE(files[2].md5,
                 QCryptographicHash::hash("1234567", QCryptographicHash::Md5).toHex());
    }

    // The folder can live in a shared drive instead of the user's own.
    void readsSharedDrive()
    {
        FakeDrive fake;
        fake.sharedDrive = true;
        fake.items = { { "book-id-0000001", "A.epub3", FakeDrive::rootId, "12345" } };
        auto drive = client(fake);
        QVector<drive::File> files;
        QCOMPARE(drive.list(files), drive::Error::None);
        QCOMPARE(files.size(), 1);
        QByteArray data;
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::None);
        QCOMPARE(data, "12345");
    }

    // A long sync can outlive its token.
    void refreshesExpiredToken()
    {
        FakeDrive fake;
        fake.items = { { "book-id-0000001", "A.epub", FakeDrive::rootId, "12345" } };
        auto drive = client(fake);
        QVector<drive::File> files;
        QCOMPARE(drive.list(files), drive::Error::None);
        fake.rejectTokens = 1;
        QByteArray data;
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::None);
        QCOMPARE(data, "12345");
        QCOMPARE(fake.count("/token"), 2);
        fake.rejectTokens = 100;
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::KeyRejected);
        QCOMPARE(fake.count("/token"), 3);
    }

    // Each failure keeps the reason that the user can act on.
    void mapsErrors()
    {
        QVector<drive::File> files;
        {
            FakeDrive fake;
            fake.tokenStatus = 400;
            QCOMPARE(client(fake).list(files), drive::Error::KeyRejected);
            fake.tokenStatus = 503;
            QCOMPARE(client(fake).list(files), drive::Error::Failed);
            fake.tokenStatus = 200;
            // The project never enabled the Drive API, or asked too often.
            fake.forbidden = "accessNotConfigured";
            QCOMPARE(client(fake).list(files), drive::Error::ApiDisabled);
            fake.forbidden = "userRateLimitExceeded";
            QCOMPARE(client(fake).list(files), drive::Error::Failed);
            fake.forbidden.clear();
            fake.folderShared = false;
            QCOMPARE(client(fake).list(files), drive::Error::FolderNotShared);
        }
        {
            const FakeDrive fake;
            auto endpoints = fake.endpoints();
            endpoints.token.setPort(1);
            drive::Client offline(*drive::parseKey(fake.keyFile()),
                                  *drive::parseFolder(fake.folderFile()), {}, endpoints);
            QCOMPARE(offline.list(files), drive::Error::Offline);
        }
        FakeDrive fake;
        fake.items = { { "book-id-0000001", "A.epub", FakeDrive::rootId, "12345" } };
        fake.stall = true;
        QElapsedTimer started;
        auto drive = client(fake, [&] { return started.isValid() && started.elapsed() > 100; });
        QCOMPARE(drive.list(files), drive::Error::None);
        started.start();
        QByteArray data;
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::Cancelled);
        QVERIFY(started.elapsed() < 1000);
    }

    // The token stays with the API when Drive sends a download elsewhere.
    void redirectDropsToken()
    {
        FakeDrive fake;
        fake.items = { { "book-id-0000001", "A.epub", FakeDrive::rootId, "12345" } };
        auto drive = client(fake);
        fake.redirect = "same";
        QByteArray data;
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::None);
        QCOMPARE(data, "12345");
        fake.redirect = "foreign";
        const auto sent = fake.requests.size();
        QCOMPARE(download(drive, "book-id-0000001", data), drive::Error::Failed);
        QCOMPARE(fake.requests.size(), sent + 1);
    }
};

QTEST_GUILESS_MAIN(DriveClientTests)
#include "client_test.moc"
