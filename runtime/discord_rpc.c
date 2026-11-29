// Discord Rich Presence: "Playing " RT_PORT_NAME with the elapsed play time in the player's Discord status, through
// the local IPC of a running Discord client (platform.h's plat_ipc_*). Nothing leaves the machine but the activity
// itself: the application's name, the play time and its art, no game version, place or anything of the play. On by
// default, as other ports' statuses are; nothing is sent while REKARINA_DISCORD_RPC is 0 (the settings menu's Menu tab),
// and Discord's own activity settings can hide it. REKARINA_DISCORD_APP_ID names the application whose name and
// artwork Discord shows — the default
// is the build's own application (cfg.c: "Rekarina" for OoT, "TotK Recomp" for TotK); a
// player who wants their own name or art registers an application at discord.com/developers and puts its id in the
// ini file — and REKARINA_DISCORD_IMAGE the key of its uploaded art asset ("discord-icon" for Rekarina: Discord names an
// asset after the uploaded file and keeps that key).
//
// One host thread owns the connection and never holds a virtual core (kernel.c: host work runs without one). It
// re-reads the settings when cfg_version changes (a menu change reaches it within half a second), connects to the
// first of Discord's discord-ipc-0..9 pipes that answers, and writes the activity again every 60 s: that write is
// the keep-alive, and one that fails closes the connection and tries again 15 s later. Discord clears the status by
// itself when the process ends and the pipe closes, so there is no shutdown path. Every answer frame is read and
// discarded: unread, they would fill the pipe's buffer and block the client's writes.
//
// The protocol is the documented IPC one (discord-rpc's src/rpc_connection.h): a frame is <opcode u32 little
// endian><length u32><length bytes of JSON>, with Handshake 0, Frame 1, Close 2, Ping 3 and Pong 4. The handshake
// (opcode 0) carries {"v":1,"client_id":...} and is answered by a Ready frame (opcode 1); every command,
// SET_ACTIVITY here, is a frame (opcode 1) answered by one, and a Ping the client sends is echoed as a Pong. A
// client that speaks another numbering (an early arRPC did) answers the handshake with a Close. --probe-discord
// runs the same exchange once, without the game and without the setting being on.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

enum { OP_HANDSHAKE = 0, OP_FRAME = 1, OP_CLOSE = 2, OP_PING = 3, OP_PONG = 4 };

#define APP_ID_CAP 24    // a Discord snowflake: at most 20 digits
#define IMAGE_KEY_CAP 64
#define ANSWER_CAP 8192  // the Ready frame carries the client's config; a few KiB

// A settings value that fits the JSON below without escaping: the app id is digits, an asset key letters, digits,
// '_' and '-' (what Discord's developer portal accepts for an asset key).
static int valid_app_id(const char *s) {
    size_t n = strlen(s);
    if (!n || n > 20) return 0;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}

static int valid_image_key(const char *s) {
    size_t n = strlen(s);
    if (!n || n >= IMAGE_KEY_CAP) return 0;
    for (const char *p = s; *p; p++)
        if ((*p < 'a' || *p > 'z') && (*p < 'A' || *p > 'Z') && (*p < '0' || *p > '9') && *p != '_' && *p != '-')
            return 0;
    return 1;
}

// The setting's value, or its default when the value does not fit the protocol (logged: the player sees why their
// own app does not show). Called on the presence thread and by the probe, after cfg_version changed or once.
static void read_setting(const char *name, char *out, size_t cap, int (*valid)(const char *)) {
    const char *v = cfg_value(name);
    if (valid(v)) {
        snprintf(out, cap, "%s", v);
        return;
    }
    snprintf(out, cap, "%s", cfg_meta(name)->def);
    rt_log("discord: %s does not fit what the Rich Presence protocol takes; using %s", name + strlen("REKARINA_"), out);
}

static void le32(uint8_t *at, uint32_t v) {
    at[0] = (uint8_t)v, at[1] = (uint8_t)(v >> 8), at[2] = (uint8_t)(v >> 16), at[3] = (uint8_t)(v >> 24);
}

static int write_frame(PlatIpc *p, uint32_t op, const char *json) {
    uint8_t head[8];
    le32(head, op);
    le32(head + 4, (uint32_t)strlen(json));
    return plat_ipc_write(p, head, sizeof head) && plat_ipc_write(p, json, strlen(json));
}

// One frame off the wire, its 8-byte header in as many reads as the peer made, then its payload; a payload longer
// than cap-1 fills buf with its first cap-1 bytes and the rest is still consumed. *op gets the opcode; buf is
// NUL-terminated. 1 on a whole frame, 0 when the deadline passed, -1 when the connection broke.
static int read_one_frame(PlatIpc *p, uint32_t *op, char *buf, size_t cap, uint64_t deadline) {
    uint8_t head[8];
    size_t got = 0;
    while (got < sizeof head) {
        uint32_t left = deadline > plat_now_ms() ? (uint32_t)(deadline - plat_now_ms()) : 0;
        int n = plat_ipc_read(p, head + got, sizeof head - got, left);
        if (n < 0) return -1;
        if (!n) {
            if (plat_now_ms() >= deadline) return 0;
            continue;
        }
        got += (size_t)n;
    }
    *op = head[0] | head[1] << 8 | head[2] << 16 | (uint32_t)head[3] << 24;
    uint32_t len = head[4] | head[5] << 8 | head[6] << 16 | (uint32_t)head[7] << 24;
    size_t taken = 0;
    while (taken < len) {
        size_t want = len - taken > cap - 1 ? cap - 1 : len - taken;
        uint32_t left = deadline > plat_now_ms() ? (uint32_t)(deadline - plat_now_ms()) : 0;
        int n = plat_ipc_read(p, buf, want, left);
        if (n < 0) return -1;
        if (!n) {
            if (plat_now_ms() >= deadline) return 0;
            continue;
        }
        taken += (size_t)n;
    }
    buf[taken < cap - 1 ? taken : cap - 1] = 0;
    return 1;
}

// The next frame that is not a Ping: a Ping the client sent to see we are alive is echoed as a Pong with its own
// payload, a Close (the client told us it is done) counts as a broken connection so the caller connects again
// later. Same return values as read_one_frame; the deadline covers the whole exchange.
static int read_frame(PlatIpc *p, uint32_t *op, char *buf, size_t cap, uint32_t ms) {
    uint64_t deadline = plat_now_ms() + ms;
    for (;;) {
        int r = read_one_frame(p, op, buf, cap, deadline);
        if (r != 1) return r;
        if (*op == OP_PING) {
            uint8_t head[8];
            size_t n = strlen(buf);
            le32(head, OP_PONG);
            le32(head + 4, (uint32_t)n);
            if (!plat_ipc_write(p, head, sizeof head) || !plat_ipc_write(p, buf, n)) return -1;
            continue;
        }
        if (*op == OP_CLOSE) return -1;
        return 1;
    }
}

// The first of Discord's pipes that completes a handshake. NULL when no client is running or none answered in time;
// the caller tries again later.
static PlatIpc *connect_client(const char *app_id) {
    for (int i = 0; i < 10; i++) {
        char name[32], json[160];
        snprintf(name, sizeof name, "discord-ipc-%d", i);
        PlatIpc *p = plat_ipc_connect(name);
        if (!p) continue;
        snprintf(json, sizeof json, "{\"v\":1,\"client_id\":\"%s\"}", app_id);
        if (!write_frame(p, OP_HANDSHAKE, json)) {
            plat_ipc_close(p);
            continue;
        }
        uint32_t op = 0;
        char answer[ANSWER_CAP];
        if (read_frame(p, &op, answer, sizeof answer, 2000) == 1 && op == OP_FRAME) return p;   // the Ready event
        plat_ipc_close(p);   // this pipe answered but not with a Ready frame in 2 s: the next may belong to a client
    }
    return NULL;
}

static uint32_t next_nonce(void) {
    static volatile int32_t n;
    return (uint32_t)plat_inc32(&n);
}

// OoT: the status's first line (oot_place_names.c: the place in the game's own words and the hero's age); 0 none.
__attribute__((weak)) int oot_place_status(char *out, size_t n) { (void)out, (void)n; return 0; }

// s as a JSON string body (quotes, backslashes and control bytes escaped; UTF-8 as it is) into out; 0 if it did not fit.
static int json_text(char *out, size_t cap, const char *s) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (o + 7 >= cap) return 0;
        if (*p == '"' || *p == '\\') out[o++] = '\\', out[o++] = (char)*p;
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = 0;
    return 1;
}

// The activity as one SET_ACTIVITY frame: the process's start as the timestamp Discord counts the elapsed time from,
// the application's art asset with the port's name as its hover text, and, in OoT while the hero is in play, a first
// line with the place in the game's own words and his age ("details") and a second with his hearts ("state"; the
// owner's choice, 2026-11-24, as another port of the game shows them). Discord shows the application's name as
// "Playing <name>". 1 when the client answered (a slow
// answer that ran out of the 2 s read is fine: the next drain takes it), 0 when the connection broke. *accepted: 1
// when the answer is the client's SET_ACTIVITY reply, 0 for an ERROR event (its message logged), -1 when no answer
// was read.
static int send_activity(PlatIpc *p, const char *image, const char *details, int *accepted) {
    char json[1400], esc[400] = "", line[900] = "", first[200] = "";
    uint64_t start = (plat_unix_time_ns() - plat_process_uptime_ns()) / 1000000000ull;
    // details holds the first line and, after a '\n', the second ("state": the hero's hearts)
    const char *nl = details ? strchr(details, '\n') : NULL;
    snprintf(first, sizeof first, "%.*s", details ? (int)(nl ? (size_t)(nl - details) : strlen(details)) : 0,
             details ? details : "");
    if (strlen(first) >= 2 && json_text(esc, sizeof esc, first))   // (Discord takes 2 to 128 letters)
        snprintf(line, sizeof line, "\"details\":\"%s\",", esc);
    if (nl && strlen(nl + 1) >= 2 && json_text(esc, sizeof esc, nl + 1)) {
        size_t o = strlen(line);
        snprintf(line + o, sizeof line - o, "\"state\":\"%s\",", esc);
    }
    snprintf(json, sizeof json,
             "{\"cmd\":\"SET_ACTIVITY\",\"nonce\":\"%u\",\"args\":{\"pid\":%lu,\"activity\":{%s\"timestamps\":"
             "{\"start\":%llu},\"assets\":{\"large_image\":\"%s\",\"large_text\":\"" RT_PORT_NAME "\"}}}}",
             next_nonce(), (unsigned long)plat_process_id(), line, (unsigned long long)start, image);
    *accepted = -1;
    if (!write_frame(p, OP_FRAME, json)) return 0;
    uint32_t op = 0;
    char answer[ANSWER_CAP];
    int r = read_frame(p, &op, answer, sizeof answer, 2000);
    if (r == 1 && op == OP_FRAME) {
        if (strstr(answer, "\"evt\":\"ERROR\"")) {
            const char *m = strstr(answer, "\"message\":\"");
            rt_log("discord: the client refused the activity: %.200s", m ? m + 11 : answer);
            *accepted = 0;
        } else if (strstr(answer, "\"cmd\":\"SET_ACTIVITY\"")) {
            *accepted = 1;
        }
    }
    return r >= 0;
}

// ---- the presence thread

static void discord_main(void *arg) {
    (void)arg;
    unsigned seen = 0;
    char app_id[APP_ID_CAP], image[IMAGE_KEY_CAP];
    read_setting("REKARINA_DISCORD_APP_ID", app_id, sizeof app_id, valid_app_id);
    read_setting("REKARINA_DISCORD_IMAGE", image, sizeof image, valid_image_key);
    PlatIpc *ipc = NULL;
    uint64_t retry_at = 0, send_at = 0, sent_ms = 0;
    int said_no_client = 0;
    char details[160] = "", sent[160] = "";
    for (;;) {
        unsigned v = cfg_version();
        if (v != seen) {   // the settings changed (the menu writes them): pick the new ones up at once
            seen = v;
            read_setting("REKARINA_DISCORD_APP_ID", app_id, sizeof app_id, valid_app_id);
            read_setting("REKARINA_DISCORD_IMAGE", image, sizeof image, valid_image_key);
            if (ipc) plat_ipc_close(ipc), ipc = NULL;   // the new app id needs a new handshake; the image is resent
            said_no_client = 0;
        }
        if (!cfg_bool("REKARINA_DISCORD_RPC")) {
            if (ipc) plat_ipc_close(ipc), ipc = NULL;
            plat_sleep_ms(500);
            continue;
        }
        if (!ipc && plat_now_ms() >= retry_at) {
            ipc = connect_client(app_id);
            if (!ipc) {
                retry_at = plat_now_ms() + 15000;
                if (!said_no_client)
                    rt_log("discord: no client is running; trying again every 15 s while the setting is on");
                said_no_client = 1;
            } else {
                rt_log("discord: connected (app %s)", app_id);
                send_at = 0;
                said_no_client = 0;
            }
        }
        // the place and hearts lines: a change goes out at once, but not sooner than 15 s after the last send (Discord
        // takes about five activity updates in 20 s)
        if (!oot_place_status(details, sizeof details)) details[0] = 0;
        if (ipc && send_at && strcmp(details, sent) && plat_now_ms() >= sent_ms + 15000) send_at = plat_now_ms();
        if (ipc && plat_now_ms() >= send_at) {
            int accepted;
            if (send_activity(ipc, image, details, &accepted)) {
                // the log gets the lines when the first (the place) changes, not each change of the hearts
                size_t a = strcspn(details, "\n"), b = strcspn(sent, "\n");
                if (accepted == 1 && (a != b || strncmp(details, sent, a))) {
                    const char *nl = strchr(details, '\n');
                    rt_log("discord: the status now shows \"%.*s\"%s%s%s", (int)a, details, nl ? " and \"" : "",
                           nl ? nl + 1 : "", nl ? "\"" : "");
                }
                snprintf(sent, sizeof sent, "%s", details), sent_ms = plat_now_ms();
                if (accepted == 1 && !send_at)   // the first send of a connection: the log says the status is shown
                    rt_log("discord: the client accepted the activity: \"Playing " RT_PORT_NAME "\" with the play time");
                send_at = plat_now_ms() + 60000;
            } else {
                rt_log("discord: the connection broke; reconnecting");
                plat_ipc_close(ipc);
                ipc = NULL;
                retry_at = plat_now_ms() + 15000;
            }
        }
        plat_sleep_ms(500);
    }
}

void discord_init(void) {
    if (!plat_thread_spawn(discord_main, NULL, "discord", 0)) rt_log("discord: cannot start the presence thread");
}

// ---- --probe-discord: the exchange above without the game and the setting; needs no game files

int probe_discord(void) {
    static int fails;
#define CHECK(c, what) do { if (!(c)) { fails++; fprintf(stderr, "FAIL discord: %s\n", what); } } while (0)
    char app_id[APP_ID_CAP], image[IMAGE_KEY_CAP];
    read_setting("REKARINA_DISCORD_APP_ID", app_id, sizeof app_id, valid_app_id);
    read_setting("REKARINA_DISCORD_IMAGE", image, sizeof image, valid_image_key);
    PlatIpc *p = connect_client(app_id);
    if (!p) {
        fprintf(stderr, "discord: probe skipped: no client on discord-ipc-0..9\n");
        return 0;
    }
    fprintf(stderr, "discord: connected (app %s)\n", app_id);
    int accepted;
    CHECK(send_activity(p, image, "Probe - Child\n\xe2\x9d\xa4\xef\xb8\x8f 3\xc2\xbe/4", &accepted),
          "SET_ACTIVITY written and answered");
    CHECK(accepted == 1, "the client accepted the activity (its SET_ACTIVITY reply, no ERROR event)");
    fprintf(stderr, "discord: activity set; the status shows it for ten seconds, then the connection closes\n");
    plat_sleep_ms(10000);
    plat_ipc_close(p);
    fprintf(stderr, "discord: probe %s\n", fails ? "FAILED" : "passed");
    return fails != 0;
#undef CHECK
}
