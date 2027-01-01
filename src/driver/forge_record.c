/** @file forge_record.c
 * @brief Record compiler inputs for the build scheduler and editor snapshots. */
#define _POSIX_C_SOURCE 200809L
#include "forge_record.h"
#include "host.h"
#include "sha256.h"
#include <stdio.h>
#include <string.h>

/* Keep active manifests local to the current compiler request. */
static _Thread_local FILE *sink;
static _Thread_local Buf *mirror;

/** @brief Start a versioned in-memory manifest or detach it when passed NULL. */
void forgeMirror(Buf *manifest) {
    mirror = manifest;
    if (mirror) bufPutn(mirror, "version\0001", sizeof "version\0001");
}

/** @brief Copy validated probe events into the scheduler's open record.
 * The scheduler writes its own version and completion markers. */
void forgeReplayInputs(const Buf *manifest) {
    if (!sink) return;
    const size_t header = sizeof "version\0001", tail = sizeof "complete\0001";
    if (manifest->len >= header + tail)
        fwrite(manifest->data + header, 1, manifest->len - header - tail, sink);
}

/** @brief Start a private, versioned event stream. */
bool forgeBegin(const char *path) {
    sink = hostOpen(path, "wb");
    if (!sink) return false;
    forgeEvent("version", "1");
    return true;
}

/** @brief Check all buffered output before allowing the caller to publish. */
bool forgeEnd(bool success) {
    if (!sink) return true;
    if (success) forgeEvent("complete", "1");
    bool ok = !ferror(sink);
    if (fclose(sink)) ok = false;
    sink = NULL;
    return ok;
}

/** @brief Report whether this build has an external scheduler. */
bool forgePlanning(void) { return sink != NULL; }

/** @brief Write a key and a value without using a shell quoting convention. */
void forgeEvent(const char *kind, const char *value) {
    /* Scheduler telemetry is not an editor input. A query hit must expose
     * exactly the same manifest as its independent worker would produce. */
    if (mirror && strcmp(kind, "procedures") && strcmp(kind, "mir_reuse") && strcmp(kind, "graph")) {
        bufPutn(mirror, kind, strlen(kind)+1);
        bufPutn(mirror, value, strlen(value)+1);
    }
    if (!sink) return;
    fwrite(kind, 1, strlen(kind) + 1, sink);
    fwrite(value, 1, strlen(value) + 1, sink);
}

/** @brief Capture exactly the bytes handed to the compiler. */
void forgeSource(const char *path, const char *text, size_t size) {
    if (!sink && !mirror) return;
    Sha256 state;
    unsigned char bytes[32];
    char hex[65];
    sha256Init(&state);
    sha256Update(&state, text, size);
    sha256Final(&state, bytes);
    sha256Hex(bytes, hex);
    forgeEvent("sha256", hex);
    forgeEvent("input", path);
}

/** @brief Preserve the order of all implicit, module and user supplied arguments. */
int forgeNative(char **argv, const char *source, const char *output) {
    forgeEvent("source", source);
    forgeEvent("output", output);
    for (size_t i = 0; argv[i]; ++i) forgeEvent("arg", argv[i]);
    return ferror(sink) ? 1 : 0;
}
