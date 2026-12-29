#pragma once
#include "drive_client.h"
#include "platform/api/sync_network.h"

namespace kobalt::kindle {
class Window;
}

namespace kobalt::kindle::drive {
struct Services
{
    // Defaults to the window's Wi-Fi service and Google's addresses.
    SyncNetworkFactory network;
    Endpoints endpoints;
};

// Adds Import from Google Drive to the Library menu if `<profile>/google-drive/` has
// the user's key.json and folder.txt. An import starts only from that menu item.
void install(Window &window, const QString &profile, const QString &libraryRoot,
             Services services = {});
} // namespace kobalt::kindle::drive
