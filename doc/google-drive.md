# Google Drive on Kindle

This fork can download books from one private Google Drive folder to a Kindle. In the Kobalt Library, tap **More > Import from Google Drive**. New books go to `documents/Google Drive` and appear in the Library.

## Set up

You need a Google Cloud service account. It is a separate account that can open only what you share with it.

1. In [Google Cloud](https://console.cloud.google.com/), create a project and enable the **Google Drive API**.
2. Under **IAM & Admin > Service Accounts**, create an account. It needs no roles.
3. Open the account and choose **Keys > Add key > Create new key > JSON**. Rename the downloaded file to `key.json`.
4. In Google Drive, share your books folder with the service account's email address as **Viewer**.
5. Create a plain text file named `folder.txt` that contains only the folder's link.
6. Start Kobalt on the Kindle once, then exit it. Connect the Kindle over USB and create a `google-drive` folder inside `kobalt/data`. Copy both files into it. If the menu item doesn't appear, check that the names aren't `key.json.json` or `folder.txt.txt`. Windows can hide the last part.
7. Eject the Kindle and start Kobalt. The menu item appears only when both files are there.

Anyone who holds the Kindle can copy the key. It gives read access to the folders you shared with that account. To revoke it, delete the key in Google Cloud. Never commit a key to this repository.

## What an import does

- An import starts only when you tap the menu item. If Wi-Fi is off, Kobalt turns it on and then off again afterwards. It does not override airplane mode.
- Kobalt downloads EPUB and Markdown files, including those in subfolders. It skips other files, Google documents and shortcuts.
- Kobalt never changes Google Drive. A book you delete from Drive stays on the Kindle.
- A book you delete from the Kindle is not downloaded again. To get it back, upload it to Drive again as a new file.
- If you replace a book in Drive with a new version of the same file, Kobalt does not download it. Upload it as a new file instead.
- Kobalt does not replace files on the Kindle. If a different file has the same name, the new book gets a number.
- Opening a book lets the current download finish. The rest of the import continues when you return to the Library.
- Sleep, USB and closing Kobalt stop the import. Import again to download the remaining books. For a large first import, tap the screen now and then to keep the Kindle awake.
- Kobalt keeps 100 MB of storage free.

Kobalt records finished downloads in `kobalt/data/google-drive/downloads.json`. If you remove that file, the next import also downloads the books you deleted from the Kindle.

## Update this fork

`main` stays an exact copy of the [original repository](https://github.com/nicoverbruggen/kobalt). The Google Drive commits stay on `feature/google-drive-kindle`. Add the original once:

```sh
git remote add upstream https://github.com/nicoverbruggen/kobalt.git
```

For each update, move the Google Drive commits on top of the new version:

```sh
git fetch upstream
git switch main
git merge --ff-only upstream/main
git switch feature/google-drive-kindle
git rebase main
```

Then run the checks below and build the [Kindle package](building.md#kindle). Leave the [OTA URLs](building.md#ota-urls) blank, because an update from the original would remove this feature.

The code is in `src/hosts/kindle/google_drive/` and its tests are in `tests/integration/kindle/google_drive/`. These original files have small additions, so a conflict can only be here:

| File | Addition |
| --- | --- |
| `assets/en.strings` | The `google drive` block |
| `cmake/targets/kindle.cmake` | The last lines, which add the new code |
| `src/app/library/library_view.h`, `library_view.cpp` | The optional `syncGoogleDrive` menu item |
| `src/hosts/kindle/main.cpp` | The include and the `drive::install` call |
| `src/hosts/kindle/window.h`, `window.cpp` | `downloadNetwork()` and the `deviceSleeping` signal |
| `tests/integration/kindle/tests.cmake` | The include for the tests |
| `doc/reader.md` | The link to this page |

## Checks

The tests use a local server and a temporary key. They never contact Google. They need the headers of OpenSSL 3, from Homebrew's `openssl@3` on a Mac or `libssl-dev` on Linux. Without them, CMake shows a warning and leaves these tests out. The pinned Linux image doesn't have them, so CI does not run these tests.

```sh
cmake --build --preset mac-tests
ctest --preset mac -R 'libraryDrive|lifecycle.kindle'
```

The Kindle SDK has OpenSSL's `libcrypto` but not its headers, so `crypto.h` declares the functions that signing in uses. The client test compares them with the real headers.
