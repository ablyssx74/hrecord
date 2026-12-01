// Whether a newer hrecord has been published, and the window that offers it. Shared by hrecord (which offers it after a
// recording) and hrecord_mixer (which offers it a little after it opens): either may be started on its own, without the
// other, and the user should hear of a newer version whichever it is.
#ifndef HRECORD_UPDATE_CHECK_H
#define HRECORD_UPDATE_CHECK_H

#include <Directory.h>
#include <Entry.h>
#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>
#include <String.h>
#include <image.h>

#include <curl/curl.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unistd.h>

static size_t UpdateCheckWrite(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

// Whether version `other` ("v1.17.5") comes after version `own`; text that is not a version does not.
static bool IsNewerVersion(const char* other, const char* own) {
    int a[3], b[3];
    if (sscanf(other, "v%d.%d.%d", &a[0], &a[1], &a[2]) != 3 || sscanf(own, "v%d.%d.%d", &b[0], &b[1], &b[2]) != 3)
        return false;
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i])
            return a[i] > b[i];
    }
    return false;
}

// Fetches the latest published VERSION file; true, with the version in `newer`, when it is newer than the one baked into
// this binary (HRECORD_VERSION, from the VERSION file: see the Makefile).
static bool HrecordNewerVersion(char* newer, size_t size) {
    const char* targetUrl = "https://raw.githubusercontent.com/ablyssx74/hrecord/refs/heads/main/VERSION";
    CURL* curl = curl_easy_init();
    if (curl == nullptr)
        return false;
    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, targetUrl);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, UpdateCheckWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "hrecord-update-checker/1.0");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    const CURLcode result = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    if (result != CURLE_OK)
        return false;
    BString remoteVersion(response.c_str());
    remoteVersion.Trim();
    if (remoteVersion.Length() < (int32)size && IsNewerVersion(remoteVersion.String(), HRECORD_VERSION)) {
        strlcpy(newer, remoteVersion.String(), size);
        return true;
    }
    return false;
}

// The download window's program, next to this one (a build that is not installed) or among the installed data; run as a copy
// from the cache folder, as the installed one is replaced along with the rest of the package. false: it could not be started.
static bool HrecordStartUpdateHelper(const char* newVersion) {
    BString helper;
    const directory_which places[] = { B_USER_DATA_DIRECTORY, B_SYSTEM_DATA_DIRECTORY };
    image_info image;
    int32 cookie = 0;
    while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
        if (image.type != B_APP_IMAGE)
            continue;
        BPath own(image.name), folder;
        if (own.GetParent(&folder) == B_OK && folder.Append("hrecordUpdateHelper") == B_OK && BEntry(folder.Path()).Exists())
            helper = folder.Path();
        break;
    }
    for (directory_which which : places) {
        BPath path;
        if (helper.Length() == 0 && find_directory(which, &path) == B_OK
            && path.Append("hrecord/hrecordUpdateHelper") == B_OK && BEntry(path.Path()).Exists())
            helper = path.Path();
    }
    BPath cache;
    if (helper.Length() == 0 || find_directory(B_USER_CACHE_DIRECTORY, &cache) != B_OK || cache.Append("hrecord") != B_OK
        || create_directory(cache.Path(), 0755) != B_OK || cache.Append("hrecordUpdateHelper") != B_OK
        || helper.FindFirst('\'') >= 0 || strchr(cache.Path(), '\'') != nullptr)
        return false;
    // (an earlier one may still be open: then the copy fails, and that one is the window the user sees)
    BString copy("cp -a '");
    copy << helper << "' '" << cache.Path() << "' 2>/dev/null";
    system(copy.String());
    if (!BEntry(cache.Path()).Exists())
        return false;
    const pid_t child = fork();
    if (child < 0)
        return false;
    if (child == 0) {
        // on its own: it outlives this program, and holds none of the pipes the mixer reads
        setsid();
        const int nothing = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; fd++)
            dup2(nothing, fd);
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        execl(cache.Path(), cache.Path(), newVersion, HRECORD_VERSION, (char*)NULL);
        _exit(127);
    }
    return true;
}

#endif	// HRECORD_UPDATE_CHECK_H
