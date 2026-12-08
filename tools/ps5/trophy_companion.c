// trophy_companion: a resident PS5 payload that shows the title's trophy toasts with libSceNotification.
//
// Why a payload: a title process does not get libSceNotification loaded (console, 08/12/2026, T-045: the title's
// sceNotificationSend import stayed 0 and its first call jumped to address 0), while a payload has it (the payload
// SDK's samples and other homebrew call it from payloads). So the title builds the toast's JSON (runtime/trophies/
// ps5_trophy_notify.c) and hands it over the loopback; this posts it and answers with the system's return code.
// Without this payload the title uses the kernel's text-only toast.
//
// Sent once to the ELF loader (port 9021; tools/ps5/trophy_companion.py send HOST). It listens on 127.0.0.1 only (never
// the network) on COMPANION_PORT for one-line commands, one per connection, each answered with one line:
//   ping           ok trophy-companion <version>
//   toast <json>   rc 0x<hex>   (sceNotificationSend(0xFE: the system's user, logged, json)); err ... when refused here
//   exit           ok bye, and the payload ends
// A second copy finds the port taken and exits, so sending it again is harmless. A line is at most COMPANION_LINE_MAX
// bytes and must arrive within READ_MS: a stuck client cannot hold the loop. At start it posts one toast of its own
// ("running").
//
// Build: uv run tools/ps5/trophy_companion.py build. Host test (tests/runtime/test_trophies.py): built with
// -DCOMPANION_HOST_TEST, the call is a stub that appends each payload to the file named by argv[2], and argv[1] is the
// port. SPDX-License-Identifier: MIT
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define COMPANION_VERSION 1
#define COMPANION_PORT 9032   // titlectl's 9031 + 1 (tools/ps5/titlectl.c); runtime/core/boot/mkw_trophies.c uses it
#define COMPANION_LINE_MAX 16384        // a toast's JSON is ~1-2 KB (ps5_trophy_notify.c's PAYLOAD_MAX is 4096)
#define READ_MS 2000

#ifdef COMPANION_HOST_TEST
static const char *record_path;
static int sceNotificationSend(int user_id, bool logged, const char *payload) {
    FILE *f = fopen(record_path, "ab");
    if (f) fprintf(f, "%d %d %s\n", user_id, logged, payload), fclose(f);
    return strstr(payload, "\"refuse-me\"") ? (int)0x80020001 : 0;   // the tests' refusal
}
#else
int sceNotificationSend(int user_id, bool logged, const char *payload);
#endif

static const char STARTED[] =
    "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":\"Downloads\","
    "\"useCaseId\":\"IDC\",\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,"
    "\"viewData\":{\"icon\":{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}},"
    "\"message\":{\"body\":\"Trophy companion running\"},\"subMessage\":{\"body\":\"Mario Kart World: Pit Stop\"}},"
    "\"platformViews\":{\"previewDisabled\":{\"viewData\":{\"message\":{\"body\":\"Trophy companion running\"}}}}},"
    "\"localNotificationId\":\"pitstop-companion\"}";

static void reply(int fd, const char *line) {
    size_t n = strlen(line), off = 0;
    while (off < n) {
        ssize_t w = send(fd, line + off, n - off, 0);
        if (w <= 0) return;
        off += (size_t)w;
    }
}

// One line into buf (without its newline): 1, or 0 when it is too long, cut off or late
static int read_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = recv(fd, buf + n, cap - 1 - n, 0);
        if (r <= 0) return 0;
        n += (size_t)r;
        buf[n] = 0;
        char *nl = memchr(buf, '\n', n);
        if (nl) {
            *nl = 0;
            if (nl > buf && nl[-1] == '\r') nl[-1] = 0;
            return 1;
        }
    }
    return 0;
}

// One connection's command; 1 when the payload should end
static int serve(int fd) {
    static char line[COMPANION_LINE_MAX];
    struct timeval tv = {READ_MS / 1000, (READ_MS % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (!read_line(fd, line, sizeof line)) {
        reply(fd, "err line too long, cut off or late\n");
        return 0;
    }
    char out[64];
    if (!strcmp(line, "ping")) {
        snprintf(out, sizeof out, "ok trophy-companion %d\n", COMPANION_VERSION);
        reply(fd, out);
    } else if (!strncmp(line, "toast ", 6) && line[6] == '{') {
        int rc = sceNotificationSend(0xFE, true, line + 6);
        snprintf(out, sizeof out, "rc 0x%08x\n", (unsigned)rc);
        reply(fd, out);
    } else if (!strcmp(line, "exit")) {
        reply(fd, "ok bye\n");
        return 1;
    } else {
        reply(fd, "err unknown command\n");
    }
    return 0;
}

int main(int argc, char **argv) {
    int port = COMPANION_PORT;
#ifdef COMPANION_HOST_TEST
    if (argc < 3) return 2;
    port = atoi(argv[1]), record_path = argv[2];
#else
    (void)argc, (void)argv;
#endif
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // the title on the same console only
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 4)) {
        close(s);   // a copy already runs
        return 0;
    }
#ifdef COMPANION_HOST_TEST
    (void)STARTED;
    printf("listening\n");
    fflush(stdout);
#else
    sceNotificationSend(0xFE, true, STARTED);
#endif
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        int quit = serve(c);
        close(c);
        if (quit) break;
    }
    close(s);
    return 0;
}
