// Adapted from MacNativeGames games/totk/runtime/motion_fusion.c @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames
// contributors).
// Six-axis sensor states (nn::hid::SixAxisSensorState) from gyro and accelerometer samples. Input per sample, in the
// Switch controller frame (x to the right, y toward the top edge, z out of the face): acceleration in G including
// gravity, as gravity reads (lying face up z = -1 G), and rotation rate in rad/s. Output per sample, as the Switch
// reports it: acceleration in G, angular velocity in revolutions per second, angle = the integrated revolutions per
// axis, direction = the controller's three axes in a reference frame whose z is up. The orientation is integrated from
// the gyro and, while the controller is not being accelerated (|a| within 15 % of 1 G), pulled toward the measured
// gravity (Mahony, gain 0.5/s: about 2 s), as the Switch's sensor fusion does; yaw has no reference and drifts with the
// gyro's bias. The newest MOTION_RING samples are kept; reads are newest first. A restart (StartSixAxisSensor) drops
// the samples before it: reads return nothing until the next sample, which starts a fresh frame and angle; sampling
// numbers go on. The feeding thread writes, guest threads read, both under the instance's SRW lock.
// The gyro's resting bias (a controller lying still reads a small rate on each axis, a few degrees a second on some
// units, which turns the aim on its own) is measured on request and taken off every sample: the Calibrate gyro row
// (motion_calibrate_start, calib_sample, the bias per controller in rekarina.ini) is adapted from the recompiler this
// port is built on, totk-pc-recomp runtime/motion_fusion.c @ 9f2a9d3e590e (pull request 1197 by palxex and its
// follow-up 0efa904d9025; MIT, Copyright (c) 2026 Valiantsin Dzerakh, notice in THIRD_PARTY_NOTICES.md). Its learning
// of the drift at rest (drift_track) is not taken: that project turned it off by default as aiming felt worse with it.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "platform/platform.h"

// A calibration skips CALIB_SETTLE samples (0.5 s at the gamepad thread's 4 ms: the button press that started it
// shakes the controller), then averages CALIB_SAMPLES (1 s).
enum { MOTION_RING = 64, CALIB_SETTLE = 125, CALIB_SAMPLES = 250 };
#define STALE_NS 200000000ull            // no sample for 200 ms: no motion
#define CALIB_TIMEOUT_NS 5000000000ull   // 5 s without a sample: the attempt gives up
// The largest per-axis standard deviation of the averaged samples (rad/s, about 2.3 deg/s) that still counts as lying
// still. The spread, not the mean, tells a moved controller from a biased one: a bias shifts every sample alike (0.14
// rad/s on one Pro Controller's z axis, measured upstream) and passes, while the noise of a resting pad stays near
// 0.01-0.02 rad/s.
#define CALIB_MAX_SPREAD 0.04

struct MotionFusion {
    PlatMutex lock;
    MotionState ring[MOTION_RING];
    uint64_t produced, last_ns;
    uint64_t first;   // produced at the last restart: older samples are not read
    double R[3][3];   // controller -> reference; row i = reference axis i in controller coordinates
    double angle[3];
    int restart;
    double gyro_bias[3];   // the controller's resting gyro (rad/s), taken off every sample while gyro_calibration is on
    int bias_valid;        // gyro_bias holds a measured or loaded estimate, so a zero is a value
    int calibrating;       // an attempt is collecting samples
    int calib_count;       // samples of the attempt so far, the skipped settle samples included
    double calib_sum[3], calib_sq[3];   // sum and sum of squares of the averaged samples, per axis
    uint64_t calib_start_ns;            // when the attempt started (the timeout)
    char calib_pad[64];    // the controller the attempt measures (input.c pad_identity), stored with the bias
    int calib_result;      // MOTION_CALIB_*: the outcome the row shows between attempts
    int persist;           // the gamepad's instance: a finished calibration goes into rekarina.ini
};

MotionFusion *motion_new(void) {
    MotionFusion *m = calloc(1, sizeof *m);
    if (!m) rt_fatal("motion: out of memory");
    plat_mutex_init(&m->lock);
    m->restart = 1;
    return m;
}

static MotionFusion *global;

static void global_init(void *arg) {
    (void)arg;
    global = motion_new();
    global->persist = 1;
}

MotionFusion *motion_global(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, global_init, NULL);
    return global;
}

static double norm3(const double v[3]) { return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
static void cross3(const double a[3], const double b[3], double out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}
// Rows, from the up row (the one the gravity correction keeps right).
static void orthonormalize(double R[3][3]) {
    double n = norm3(R[2]);
    for (int j = 0; j < 3; j++) R[2][j] /= n;
    double d = R[0][0] * R[2][0] + R[0][1] * R[2][1] + R[0][2] * R[2][2];
    for (int j = 0; j < 3; j++) R[0][j] -= d * R[2][j];
    n = norm3(R[0]);
    for (int j = 0; j < 3; j++) R[0][j] /= n;
    cross3(R[2], R[0], R[1]);
}
// A fresh orientation: z up against the measured gravity, x as close to the controller's x as that allows.
static void align_to(double R[3][3], const double acc[3]) {
    double n = norm3(acc), up[3] = {0, 0, 1}, x[3] = {1, 0, 0};
    if (n > 0.5)
        for (int j = 0; j < 3; j++) up[j] = -acc[j] / n;
    if (fabs(up[0]) > 0.9) { x[0] = 0; x[1] = 1; }
    memcpy(R[2], up, sizeof up);
    memcpy(R[0], x, sizeof x);
    orthonormalize(R);
}
// Body-frame rate: R = R * exp([w] dt), the rate plus the gravity pull.
static void integrate(double R[3][3], const double gyro[3], const double acc[3], double dt) {
    double w[3] = {gyro[0], gyro[1], gyro[2]}, n = norm3(acc);
    if (fabs(n - 1) < 0.15) {   // not being accelerated: turn the estimated down toward the measured one
        const double kp = 0.5;
        double measured[3] = {acc[0] / n, acc[1] / n, acc[2] / n}, estimated[3] = {-R[2][0], -R[2][1], -R[2][2]}, e[3];
        cross3(measured, estimated, e);
        for (int j = 0; j < 3; j++) w[j] += kp * e[j];
    }
    double rate = norm3(w), theta = rate * dt;
    if (theta < 1e-12) return;
    double k[3] = {w[0] / rate, w[1] / rate, w[2] / rate}, s = sin(theta), c = 1 - cos(theta);
    double K[3][3] = {{0, -k[2], k[1]}, {k[2], 0, -k[0]}, {-k[1], k[0], 0}}, E[3][3], out[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double kk = 0;
            for (int q = 0; q < 3; q++) kk += K[i][q] * K[q][j];
            E[i][j] = (i == j) + s * K[i][j] + c * kk;
        }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double v = 0;
            for (int q = 0; q < 3; q++) v += R[i][q] * E[q][j];
            out[i][j] = v;
        }
    memcpy(R, out, sizeof out);
    orthonormalize(R);
}

// The bias's own switch (gyro_calibration, live, default 1): off, the fusion takes the raw gyro and an attempt in
// progress is dropped. The saved biases stay in rekarina.ini, so turning it back on restores them.
int motion_calibration_enabled(void) {
    static int on = -1;
    static unsigned seen;
    unsigned v = cfg_version();
    if (on < 0 || v != seen) {
        seen = v;
        on = cfg_bool("REKARINA_GYRO_CALIBRATION");
    }
    return on;
}

// ---- The biases of every controller calibrated, one line of rekarina.ini (gyro_bias): "<id> <x> <y> <z>" entries
// separated by ";", the newest first, at most MOTION_BIAS_PADS. An id is input.c pad_identity's ("054c:0ce6/1a2b3c4d":
// the USB ids and a hash of the serial number where the controller has one), without spaces or ";".
#define MOTION_BIAS_PADS 8

int motion_bias_lookup(const char *list, const char *id, double out[3]) {
    size_t n = strlen(id);
    for (const char *p = list; p && *p && n;) {
        while (*p == ' ' || *p == ';') p++;
        const char *end = strchr(p, ';');
        if (!strncmp(p, id, n) && p[n] == ' ') {
            char *e1, *e2, *e3;
            double x = strtod(p + n, &e1), y = strtod(e1, &e2), z = strtod(e2, &e3);
            if (e1 != p + n && e2 != e1 && e3 != e2 && (!end || e3 <= end) && isfinite(x) && isfinite(y) && isfinite(z)) {
                out[0] = x, out[1] = y, out[2] = z;
                return 1;
            }
            return -1;   // the controller's entry, damaged (a hand edit): it starts uncalibrated
        }
        p = end;
    }
    return 0;
}

void motion_bias_store(const char *list, const char *id, const double b[3], char *out, size_t cap) {
    int len = snprintf(out, cap, "%s %.6f %.6f %.6f", id, b[0], b[1], b[2]), kept = 1;
    size_t n = strlen(id);
    for (const char *p = list; p && *p && kept < MOTION_BIAS_PADS && len >= 0 && (size_t)len < cap;) {
        while (*p == ' ' || *p == ';') p++;
        const char *end = strchr(p, ';');
        size_t k = end ? (size_t)(end - p) : strlen(p);
        while (k && p[k - 1] == ' ') k--;
        if (k && !(!strncmp(p, id, n) && p[n] == ' ')) {   // another controller's entry stays, after the new one
            len += snprintf(out + len, cap - (size_t)len, "; %.*s", (int)k, p);
            kept++;
        }
        p = end;
    }
    if (len < 0 || (size_t)len >= cap) snprintf(out, cap, "%s %.6f %.6f %.6f", id, b[0], b[1], b[2]);   // the new alone
}

// Writes the bias into rekarina.ini under the controller's id. Called with m->lock released: cfg_set takes cfg.c's own
// lock and cfg_save rewrites the file, and neither belongs inside the gamepad thread's hold of the fusion.
static void save_bias(const double bias[3], const char *pad, double spread) {
    char list[1024];
    motion_bias_store(cfg_get("REKARINA_GYRO_BIAS"), pad, bias, list, sizeof list);
    cfg_set("REKARINA_GYRO_BIAS", list);
    // saved now rather than at the menu's save tick, which may not run if the menu is closed first
    if (cfg_save())
        rt_log("motion: gyro bias calibrated from %d samples: %.5f %.5f %.5f rad/s (spread %.4f rad/s), saved for %s",
               CALIB_SAMPLES, bias[0], bias[1], bias[2], spread, pad);
    else
        rt_log("motion: gyro bias %.5f %.5f %.5f rad/s could not be written to rekarina.ini; it applies to this run only",
               bias[0], bias[1], bias[2]);
}

// The one timeout decision, for the sample path and the menu's poll alike: CALIB_TIMEOUT_NS without a sample since the
// attempt started or since its last sample. Called with m->lock held; the caller logs, with the lock released. A bias
// already in effect stays and the row keeps reporting it; a controller with none shows the failure.
static int calib_check_timeout(MotionFusion *m, uint64_t now) {
    uint64_t since = m->last_ns > m->calib_start_ns ? m->last_ns : m->calib_start_ns;
    if (!m->calibrating || now <= since || now - since <= CALIB_TIMEOUT_NS) return 0;
    m->calibrating = 0;
    m->calib_result = m->bias_valid ? MOTION_CALIB_DONE : MOTION_CALIB_FAILED;
    return 1;
}

// One calibration sample, m->lock held: the first CALIB_SETTLE are skipped, the next CALIB_SAMPLES averaged per axis
// into the bias unless their spread shows the controller moved. Returns 1 when the attempt ended with a new bias, -1
// when it was rejected, 0 while it goes on; *spread receives the largest per-axis standard deviation.
static int calib_sample(MotionFusion *m, const double g[3], double *spread) {
    if (++m->calib_count <= CALIB_SETTLE) return 0;
    for (int i = 0; i < 3; i++) {
        m->calib_sum[i] += g[i];
        m->calib_sq[i] += g[i] * g[i];
    }
    if (m->calib_count < CALIB_SETTLE + CALIB_SAMPLES) return 0;
    m->calibrating = 0;
    double mean[3], worst = 0;
    for (int i = 0; i < 3; i++) {
        mean[i] = m->calib_sum[i] / CALIB_SAMPLES;
        double var = m->calib_sq[i] / CALIB_SAMPLES - mean[i] * mean[i];
        double sd = var > 0 ? sqrt(var) : 0;
        if (sd > worst) worst = sd;
    }
    *spread = worst;
    if (worst > CALIB_MAX_SPREAD) {
        m->calib_result = MOTION_CALIB_MOVED;   // the bias in effect, if any, stays
        return -1;
    }
    memcpy(m->gyro_bias, mean, sizeof mean);
    m->bias_valid = 1;
    m->calib_result = MOTION_CALIB_DONE;
    m->restart = 1;   // the angle and direction start over from the new bias
    return 1;
}

void motion_feed(MotionFusion *m, const double acc[3], const double gyro_raw[3], uint64_t now) {
    const int calib_on = motion_calibration_enabled();   // read before the lock: a settings change takes cfg.c's lock
    double saved[3] = {0, 0, 0}, spread = 0;
    char saved_pad[sizeof m->calib_pad] = "";
    int ended = 0, timed_out = 0, samples = 0;
    uint64_t started = 0;
    plat_mutex_lock(&m->lock);
    double dt = m->last_ns && now > m->last_ns ? (double)(now - m->last_ns) / 1e9 : 0.004;
    if (dt > 0.05) dt = 0.004;   // a gap (no controller, sensors were off): no integration across it
    // Calibration: the player has put the controller down, so the raw gyro reads the bias. With the switch off an
    // attempt in progress is dropped.
    if (m->calibrating && !calib_on) {
        m->calibrating = 0;
        m->calib_result = m->bias_valid ? MOTION_CALIB_DONE : MOTION_CALIB_NONE;
    }
    if (m->calibrating) {
        if (calib_check_timeout(m, now)) {
            timed_out = 1, samples = m->calib_count, started = m->calib_start_ns;
        } else if ((ended = calib_sample(m, gyro_raw, &spread)) != 0) {
            memcpy(saved, ended > 0 ? m->gyro_bias : m->calib_sum, sizeof saved);
            if (ended < 0)
                for (int i = 0; i < 3; i++) saved[i] /= CALIB_SAMPLES;
            snprintf(saved_pad, sizeof saved_pad, "%s", m->calib_pad);
        }
    }
    m->last_ns = now;   // after the timeout check, which measures the gap before this sample
    // the bias applies while the switch is on; with none measured it is zero and the gyro passes unchanged
    double gyro[3];
    for (int i = 0; i < 3; i++) gyro[i] = gyro_raw[i] - (calib_on ? m->gyro_bias[i] : 0);
    if (m->restart) {
        align_to(m->R, acc);
        memset(m->angle, 0, sizeof m->angle);
        m->restart = 0;
    } else integrate(m->R, gyro, acc, dt);
    MotionState *s = &m->ring[m->produced % MOTION_RING];
    *s = (MotionState){.delta_ns = (int64_t)(dt * 1e9), .sampling = (int64_t)m->produced + 1, .attributes = 1};
    for (int i = 0; i < 3; i++) {
        double rps = gyro[i] / (2 * M_PI);
        m->angle[i] += rps * dt;
        s->acc[i] = (float)acc[i];
        s->gyro[i] = (float)rps;
        s->angle[i] = (float)m->angle[i];
        for (int j = 0; j < 3; j++) s->dir[i * 3 + j] = (float)m->R[j][i];   // direction i = controller axis i in the reference frame
    }
    m->produced++;
    // the logs run with the lock released: the log back end can be slow, and the menu thread polls this lock
    plat_mutex_unlock(&m->lock);
    if (timed_out)
        rt_log("motion: gyro calibration timed out after %.1f s (%d samples): sensor data not arriving",
               (now - started) / 1e9, samples);
    if (ended < 0)
        rt_log("motion: gyro calibration rejected, the controller moved: spread %.4f rad/s over the limit %.2f "
               "(mean %.5f %.5f %.5f rad/s)", spread, CALIB_MAX_SPREAD, saved[0], saved[1], saved[2]);
    if (ended > 0) {
        if (m->persist) save_bias(saved, saved_pad, spread);
        else rt_log("motion: gyro bias calibrated: %.5f %.5f %.5f rad/s (spread %.4f rad/s)", saved[0], saved[1],
                    saved[2], spread);
    }
}

int motion_read(MotionFusion *m, MotionState *out, int max, uint64_t now) {
    if (max <= 0) return 0;
    int n = 0;
    plat_mutex_lock_shared(&m->lock);
    if (m->produced > m->first && (now < m->last_ns || now - m->last_ns < STALE_NS)) {
        uint64_t have = m->produced - m->first < MOTION_RING ? m->produced - m->first : MOTION_RING;
        n = (int)(have < (uint64_t)max ? have : (uint64_t)max);
        for (int i = 0; i < n; i++) out[i] = m->ring[(m->produced - 1 - (uint64_t)i) % MOTION_RING];
    }
    plat_mutex_unlock_shared(&m->lock);
    return n;
}

void motion_restart(MotionFusion *m) {
    plat_mutex_lock(&m->lock);
    m->restart = 1;
    m->first = m->produced;
    m->last_ns = 0;   // the first sample after the restart integrates nothing across the stop
    memset(m->angle, 0, sizeof m->angle);
    plat_mutex_unlock(&m->lock);
}

void motion_calibrate_start(MotionFusion *m, const char *pad, uint64_t now) {
    plat_mutex_lock(&m->lock);
    m->calibrating = 1;
    m->calib_count = 0;
    memset(m->calib_sum, 0, sizeof m->calib_sum);
    memset(m->calib_sq, 0, sizeof m->calib_sq);
    m->calib_start_ns = now;
    snprintf(m->calib_pad, sizeof m->calib_pad, "%s", pad ? pad : "");
    plat_mutex_unlock(&m->lock);
}

void motion_bias_set(MotionFusion *m, const double *bias) {
    plat_mutex_lock(&m->lock);
    // an attempt that was collecting belongs to the previous controller: its samples must not complete against this one
    m->calibrating = 0;
    m->calib_count = 0;
    m->calib_pad[0] = 0;
    for (int i = 0; i < 3; i++) m->gyro_bias[i] = bias ? bias[i] : 0;
    m->bias_valid = bias != NULL;
    m->calib_result = bias ? MOTION_CALIB_DONE : MOTION_CALIB_NONE;
    plat_mutex_unlock(&m->lock);
}

int motion_calib_poll(MotionFusion *m, uint64_t now, double bias[3]) {
    plat_mutex_lock(&m->lock);
    int timed_out = calib_check_timeout(m, now);
    int st = m->calibrating ? MOTION_CALIB_COLLECTING : m->calib_result;
    uint64_t start = m->calib_start_ns;
    int count = m->calib_count;
    if (bias) memcpy(bias, m->gyro_bias, sizeof m->gyro_bias);
    plat_mutex_unlock(&m->lock);
    if (timed_out)
        rt_log("motion: gyro calibration timed out after %.1f s (%d samples): the gamepad thread stopped feeding it",
               (now - start) / 1e9, count);
    return st;
}
