#pragma once
#include "drive_client.h"

namespace kobalt::kindle::drive {
struct Options
{
    // Where books go, and the list of Drive files that were already handled.
    QString root, record;
    std::function<bool()> cancelled;
    // Checked between books, so that a started download can finish.
    std::function<bool()> paused;
    std::function<qint64(const QString &)> bytesAvailable;
};

struct Result
{
    Error error = Error::None;
    // `found` counts every readable book in the Drive folder.
    int found = 0, added = 0, failed = 0;
    bool paused = false;
};

// Turns a Drive path into a relative path that is safe on FAT storage.
QString safePath(const QString &drivePath);
// Downloads books that were not downloaded before. It never deletes or
// replaces a book. Call it on a worker.
Result sync(Client &client, const Options &options);
} // namespace kobalt::kindle::drive
