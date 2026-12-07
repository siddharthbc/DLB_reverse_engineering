/*
 * realistic_victim.c - Multi-flow DLB pipeline victim for experiment 10.
 *
 * A feedback-controlled flowing pipeline with time-varying queue occupancy.
 * Four profiles create distinct occupancy patterns; the observer (share_probe.c
 * --role observer) reads inflight_count cross-domain and tries to classify them.
 *
 * Unlike share_probe.c --role driver (which parks events at static levels),
 * this program maintains a continuously flowing pipeline where occupancy
 * tracks a time-varying target with natural noise from feedback-loop dynamics.
 *
 * Profiles:
 *   0 "web"     gentle oscillation around ~8 (low, smooth)
 *   1 "batch"   square wave between 10 and 45, 75 ms half-period (bursty)
 *   2 "stream"  square wave between 5 and 30, 50 ms half-period (periodic)
 *   3 "ramp"    linear ramp from 5 to 50 over the run duration
 *
 * With --pad, the target is a constant 55 regardless of profile (mitigation).
 */
#define _GNU_SOURCE
#include <dlb.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if !defined(__linux__)
#error "requires Linux and Intel libdlb SDK"
#endif

#define TAG          0xd1b1U
#define WORKERS      2U
#define PORTS        (WORKERS + 2U)
#define MAX_TARGET   60U
#define NFLOWS       8U
#define TICK_US      100U

#define STAT_INFLIGHT_COUNT 0x10000U
#define STAT_INFLIGHT_LIMIT 0x10001U

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct options {
    int device, cpu, profile;
    unsigned duration_ms, timeout_ms;
    bool pad;
    const char *info, *truth_csv;
};

struct bench {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t tx, sink, worker[WORKERS];
    int domain_id, in_queue, out_queue;
    int tx_id, sink_id, worker_id[WORKERS];
    int sn_group;
    unsigned credits, cq_depth, history, seq_numbers;
    bool combined;
    unsigned worker_owed[WORKERS], sink_owed;
    atomic_int alert;
};

static volatile sig_atomic_t interrupted;

static void on_signal(int signo) { (void)signo; interrupted = 1; }

static void on_alert(dlb_alert_t *alert, int domain_id, void *arg)
{
    struct bench *b = arg;
    (void)domain_id;
    if (alert->id != DLB_ALERT_DOMAIN_RESET)
        atomic_store(&b->alert, (int)alert->id + 1);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts)) {
        perror("clock_gettime"); exit(EXIT_FAILURE);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void sleep_us(unsigned us)
{
    struct timespec ts = {.tv_sec = us / 1000000U,
                          .tv_nsec = (long)(us % 1000000U) * 1000L};
    nanosleep(&ts, NULL);
}

static int api_error(const char *op)
{
    fprintf(stderr, "%s: %s\n", op, strerror(errno));
    return -1;
}

static int64_t read_stat(dlb_hdl_t dev, uint32_t sel, uint32_t id, int *err)
{
    uint64_t val = 0;
    errno = 0;
    if (dlb_get_xstats(dev, sel, id, &val)) {
        if (err) *err = errno;
        return -1;
    }
    if (err) *err = 0;
    return (int64_t)val;
}

static bool power_of_two(unsigned n) { return n && (n & (n - 1)) == 0; }

/* ---- Profile target functions ---- */

static unsigned target_web(uint64_t elapsed_ns, uint64_t duration_ns)
{
    (void)duration_ns;
    double t = (double)elapsed_ns / 1e9;
    double v = 8.0 + 3.0 * sin(2.0 * M_PI * t * 2.0)
                    + 2.0 * sin(2.0 * M_PI * t * 7.3);
    if (v < 1.0) return 1;
    if (v > MAX_TARGET) return MAX_TARGET;
    return (unsigned)v;
}

static unsigned target_batch(uint64_t elapsed_ns, uint64_t duration_ns)
{
    (void)duration_ns;
    unsigned ms = (unsigned)(elapsed_ns / 1000000);
    return (ms / 75) % 2 == 0 ? 45 : 10;
}

static unsigned target_stream(uint64_t elapsed_ns, uint64_t duration_ns)
{
    (void)duration_ns;
    unsigned ms = (unsigned)(elapsed_ns / 1000000);
    return (ms / 50) % 2 == 0 ? 30 : 5;
}

static unsigned target_ramp(uint64_t elapsed_ns, uint64_t duration_ns)
{
    if (!duration_ns) return 5;
    double frac = (double)elapsed_ns / (double)duration_ns;
    if (frac > 1.0) frac = 1.0;
    return 5 + (unsigned)(45.0 * frac);
}

static unsigned target_padded(uint64_t elapsed_ns, uint64_t duration_ns)
{
    (void)elapsed_ns; (void)duration_ns;
    return 55;
}

typedef unsigned (*target_fn)(uint64_t, uint64_t);
static const target_fn profiles[] = {target_web, target_batch, target_stream, target_ramp};
static const char *profile_names[] = {"web", "batch", "stream", "ramp"};
#define NPROFILES 4

/* ---- Domain setup (adapted from share_probe.c) ---- */

static int build_domain(struct bench *b, const struct options *o)
{
    dlb_dev_cap_t cap = {0};
    dlb_resources_t r = {0};
    dlb_create_sched_domain_t d = {0};
    dlb_create_ldb_queue_t q = {0};
    dlb_create_port_t p = {0};
    unsigned i, alloc[2] = {0, 0};
    int group = -1, pool, dir_pool = -1;

    memset(b, 0, sizeof(*b));
    atomic_init(&b->alert, 0);
    b->domain_id = b->in_queue = b->out_queue = -1;
    b->tx_id = b->sink_id = -1;
    for (i = 0; i < WORKERS; ++i) b->worker_id[i] = -1;
    b->cq_depth = 128;
    b->history = 128;
    b->credits = 1024;
    b->sn_group = -1;

    if (dlb_open(o->device, &b->dev)) return api_error("dlb_open");
    if (dlb_get_dev_capabilities(b->dev, &cap))
        return api_error("dlb_get_dev_capabilities");
    if (dlb_get_num_resources(b->dev, &r))
        return api_error("dlb_get_num_resources");
    b->combined = cap.combined_credits;

    if (!r.num_sched_domains || r.num_ldb_queues < 2 ||
        r.num_ldb_ports < PORTS ||
        r.max_contiguous_ldb_event_state_entries < PORTS * b->history) {
        fprintf(stderr, "Insufficient resources\n");
        return -1;
    }

    if (b->combined) {
        if (!r.num_credit_pools || r.num_credits < b->credits) {
            fprintf(stderr, "Insufficient combined credits\n");
            return -1;
        }
        d.num_credit_pools = 1;
        d.num_credits = b->credits;
    } else {
        if (!r.num_ldb_credit_pools || !r.num_dir_credit_pools ||
            r.max_contiguous_ldb_credits < b->credits ||
            r.max_contiguous_dir_credits < 64) {
            fprintf(stderr, "Insufficient credit pools\n");
            return -1;
        }
        d.num_ldb_credit_pools = d.num_dir_credit_pools = 1;
        d.num_ldb_credits = b->credits;
        d.num_dir_credits = 64;
    }

    for (i = 0; i < 2; ++i)
        if (dlb_get_ldb_sequence_number_allocation(b->dev, i, &alloc[i]))
            return api_error("dlb_get_ldb_sequence_number_allocation");
    for (i = 0; i < 2; ++i) {
        if (!r.num_sn_slots[i]) continue;
        if (alloc[i] >= 32 && alloc[i] <= 1024 && power_of_two(alloc[i])) {
            group = (int)i;
            break;
        }
    }
    if (group < 0) {
        fprintf(stderr, "No usable sequence-number group\n");
        return -1;
    }
    d.num_sn_slots[group] = 1;
    b->sn_group = group;
    b->seq_numbers = alloc[group];

    d.num_ldb_queues = 2;
    d.num_ldb_ports = PORTS;
    d.num_ldb_event_state_entries = PORTS * b->history;

    b->domain_id = dlb_create_sched_domain(b->dev, &d);
    if (b->domain_id < 0) return api_error("dlb_create_sched_domain");
    b->domain = dlb_attach_sched_domain(b->dev, b->domain_id);
    if (!b->domain) return api_error("dlb_attach_sched_domain");

    pool = b->combined
        ? dlb_create_credit_pool(b->domain, (int)b->credits)
        : dlb_create_ldb_credit_pool(b->domain, (int)b->credits);
    if (pool < 0) return api_error("create credit pool");
    if (!b->combined) {
        dir_pool = dlb_create_dir_credit_pool(b->domain, 64);
        if (dir_pool < 0) return api_error("create dir credit pool");
    }

    q.num_sequence_numbers = b->seq_numbers;
    b->in_queue = dlb_create_ldb_queue(b->domain, &q);
    if (b->in_queue < 0) return api_error("create input queue");
    q.num_sequence_numbers = 0;
    b->out_queue = dlb_create_ldb_queue(b->domain, &q);
    if (b->out_queue < 0) return api_error("create output queue");

    p.cq_depth = (uint16_t)b->cq_depth;
    p.num_ldb_event_state_entries = b->history;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    if (b->combined)
        p.credit_pool_id = (uint32_t)pool;
    else {
        p.ldb_credit_pool_id = (uint32_t)pool;
        p.dir_credit_pool_id = (uint32_t)dir_pool;
    }

    b->tx_id = dlb_create_ldb_port(b->domain, &p);
    if (b->tx_id < 0) return api_error("create tx port");
    b->tx = dlb_attach_ldb_port(b->domain, b->tx_id);
    if (!b->tx) return api_error("attach tx port");

    b->sink_id = dlb_create_ldb_port(b->domain, &p);
    if (b->sink_id < 0) return api_error("create sink port");
    b->sink = dlb_attach_ldb_port(b->domain, b->sink_id);
    if (!b->sink) return api_error("attach sink port");
    if (dlb_link_queue(b->sink, b->out_queue, 0))
        return api_error("link output queue");

    for (i = 0; i < WORKERS; ++i) {
        b->worker_id[i] = dlb_create_ldb_port(b->domain, &p);
        if (b->worker_id[i] < 0) return api_error("create worker port");
        b->worker[i] = dlb_attach_ldb_port(b->domain, b->worker_id[i]);
        if (!b->worker[i]) return api_error("attach worker port");
        if (dlb_link_queue(b->worker[i], b->in_queue, 0))
            return api_error("link input queue");
    }

    if (dlb_launch_domain_alert_thread(b->domain, on_alert, b))
        return api_error("launch alert thread");
    if (dlb_start_sched_domain(b->domain))
        return api_error("start domain");

    for (i = 0; i < WORKERS; ++i)
        if (dlb_enable_port_sched(b->worker[i]))
            return api_error("enable worker scheduling");

    fprintf(stderr,
        "realistic_victim: dev=/dev/dlb%d dom=%d in_q=%d out_q=%d "
        "tx=%d sink=%d w0=%d w1=%d sn_grp=%d seq=%u cred=%u\n",
        o->device, b->domain_id, b->in_queue, b->out_queue,
        b->tx_id, b->sink_id, b->worker_id[0], b->worker_id[1],
        b->sn_group, b->seq_numbers, b->credits);
    return 0;
}

static int cleanup(struct bench *b)
{
    unsigned i;
    int failed = 0;
    for (i = 0; i < WORKERS; ++i) {
        if (!b->worker[i]) continue;
        (void)dlb_disable_port_sched(b->worker[i]);
        if (b->worker_owed[i] &&
            dlb_release(b->worker[i], b->worker_owed[i]) < 0)
            failed = api_error("release worker");
        if (dlb_detach_port(b->worker[i]))
            failed = api_error("detach worker");
        b->worker[i] = NULL;
    }
    if (b->sink) {
        if (b->sink_owed && dlb_release(b->sink, b->sink_owed) < 0)
            failed = api_error("release sink");
        if (dlb_detach_port(b->sink)) failed = api_error("detach sink");
        b->sink = NULL;
    }
    if (b->tx) {
        if (dlb_detach_port(b->tx)) failed = api_error("detach tx");
        b->tx = NULL;
    }
    if (b->domain) {
        if (dlb_detach_sched_domain(b->domain))
            failed = api_error("detach domain");
        b->domain = NULL;
    }
    if (b->domain_id >= 0 && b->dev) {
        if (dlb_reset_sched_domain(b->dev, b->domain_id))
            failed = api_error("reset domain");
        b->domain_id = -1;
    }
    if (b->dev) {
        if (dlb_close(b->dev)) failed = api_error("dlb_close");
        b->dev = NULL;
    }
    return failed;
}

/* ---- Main pipeline loop ---- */

static int run_pipeline(struct bench *b, const struct options *o)
{
    target_fn get_target = o->pad ? target_padded : profiles[o->profile];
    uint64_t duration_ns = (uint64_t)o->duration_ms * UINT64_C(1000000);
    uint64_t start = now_ns();
    uint64_t next_id = 0, total_consumed = 0, send_fail = 0;
    int err = 0;
    FILE *truth = NULL;
    uint64_t next_truth = start;

    if (o->truth_csv) {
        truth = fopen(o->truth_csv, "wx");
        if (!truth) return api_error("create truth CSV");
        if (fprintf(truth, "abs_ns,elapsed_ns,target,inflight\n") < 0) {
            fclose(truth);
            return api_error("write truth header");
        }
    }

    fprintf(stderr, "pipeline: profile=%s(%d) duration=%ums pad=%d\n",
            profile_names[o->profile], o->profile, o->duration_ms, o->pad);

    while (!interrupted && !atomic_load(&b->alert)) {
        uint64_t now = now_ns();
        uint64_t elapsed = now - start;
        int64_t current;
        unsigned target, i;

        if (elapsed >= duration_ns) break;

        target = get_target(elapsed, duration_ns);
        current = read_stat(b->dev, STAT_INFLIGHT_COUNT,
                            (uint32_t)b->in_queue, &err);
        if (current < 0) current = 0;

        if ((unsigned)current < target) {
            unsigned deficit = target - (unsigned)current;
            unsigned batch = deficit < 8 ? deficit : 8;
            for (i = 0; i < batch; i++) {
                dlb_event_t e = {0};
                e.send.udata64 = next_id;
                e.send.udata16 = TAG;
                e.send.queue_id = (uint8_t)b->in_queue;
                e.send.sched_type = SCHED_ORDERED;
                e.send.flow_id = (uint16_t)(next_id % NFLOWS);
                int n = dlb_send(b->tx, 1, &e);
                if (n < 0) { api_error("dlb_send"); break; }
                if (n == 1) next_id++;
                else { send_fail++; break; }
            }
        }

        for (i = 0; i < WORKERS; i++) {
            dlb_event_t e;
            int n = dlb_recv(b->worker[i], 1, false, &e);
            if (n < 0) { api_error("dlb_recv worker"); continue; }
            if (n != 1) continue;
            b->worker_owed[i]++;
            if (e.recv.error || e.recv.udata16 != TAG) {
                fprintf(stderr, "worker validation failed: id=%" PRIu64
                        " tag=0x%x err=%u\n",
                        e.recv.udata64, e.recv.udata16, e.recv.error);
                if (truth) fclose(truth);
                return -1;
            }
            {
                dlb_event_t fwd = {0};
                fwd.send.udata64 = e.recv.udata64;
                fwd.send.udata16 = TAG;
                fwd.send.queue_id = (uint8_t)b->out_queue;
                fwd.send.sched_type = SCHED_UNORDERED;
                int fn = dlb_forward(b->worker[i], 1, &fwd);
                if (fn < 0) api_error("dlb_forward");
                else if (fn == 1) b->worker_owed[i]--;
            }
        }

        for (i = 0; i < 4; i++) {
            dlb_event_t e;
            int n = dlb_recv(b->sink, 1, false, &e);
            if (n < 0) { api_error("dlb_recv sink"); break; }
            if (n == 0) break;
            b->sink_owed++;
            if (e.recv.error || e.recv.udata16 != TAG) {
                fprintf(stderr, "consumer validation failed\n");
                if (truth) fclose(truth);
                return -1;
            }
            if (dlb_release(b->sink, 1) != 1) {
                api_error("release sink");
                break;
            }
            b->sink_owed--;
            total_consumed++;
        }

        if (truth && now >= next_truth) {
            int64_t snap = read_stat(b->dev, STAT_INFLIGHT_COUNT,
                                     (uint32_t)b->in_queue, &err);
            if (fprintf(truth, "%" PRIu64 ",%" PRIu64 ",%u,%" PRId64 "\n",
                        now, elapsed, target, snap) < 0) {
                fclose(truth);
                return api_error("write truth row");
            }
            next_truth = now + 500000;
        }

        sleep_us(TICK_US);
    }

    fprintf(stderr, "active phase done: sent=%" PRIu64 " consumed=%" PRIu64
            " send_fail=%" PRIu64 "\n", next_id, total_consumed, send_fail);

    /* Drain remaining events */
    {
        uint64_t drain_end = now_ns() +
            (uint64_t)o->timeout_ms * UINT64_C(1000000);
        uint64_t quiet_start = 0;
        while (now_ns() < drain_end && total_consumed < next_id) {
            unsigned i;
            int progress = 0;
            for (i = 0; i < WORKERS; i++) {
                dlb_event_t e;
                int n = dlb_recv(b->worker[i], 1, false, &e);
                if (n != 1) continue;
                b->worker_owed[i]++;
                progress = 1;
                {
                    dlb_event_t fwd = {0};
                    fwd.send.udata64 = e.recv.udata64;
                    fwd.send.udata16 = TAG;
                    fwd.send.queue_id = (uint8_t)b->out_queue;
                    fwd.send.sched_type = SCHED_UNORDERED;
                    if (dlb_forward(b->worker[i], 1, &fwd) == 1)
                        b->worker_owed[i]--;
                }
            }
            for (i = 0; i < 8; i++) {
                dlb_event_t e;
                int n = dlb_recv(b->sink, 1, false, &e);
                if (n != 1) break;
                b->sink_owed++;
                if (dlb_release(b->sink, 1) == 1) {
                    b->sink_owed--;
                    total_consumed++;
                    progress = 1;
                }
            }
            if (progress) {
                quiet_start = 0;
            } else {
                if (!quiet_start) quiet_start = now_ns();
                else if (now_ns() - quiet_start > 2000000) break;
                sleep_us(50);
            }
        }
    }

    fprintf(stderr, "drained: sent=%" PRIu64 " consumed=%" PRIu64 " %s\n",
            next_id, total_consumed,
            total_consumed == next_id ? "VALIDATED" : "MISMATCH");
    if (truth && fclose(truth))
        return api_error("close truth CSV");
    return total_consumed == next_id ? 0 : -1;
}

static int write_info(struct bench *b, const struct options *o)
{
    FILE *f = fopen(o->info, "w");
    if (!f) return api_error("open info file");
    fprintf(f, "pid=%ld\ndevice=%d\ndomain_id=%d\nin_queue=%d\nout_queue=%d\n"
               "tx_port=%d\nsink_port=%d\nworker0_port=%d\nworker1_port=%d\n"
               "profile=%d\nprofile_name=%s\npad=%d\n",
            (long)getpid(), o->device, b->domain_id, b->in_queue, b->out_queue,
            b->tx_id, b->sink_id, b->worker_id[0], b->worker_id[1],
            o->profile, profile_names[o->profile], o->pad);
    if (fclose(f)) return api_error("close info file");
    return 0;
}

/* ---- CLI ---- */

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
        "Usage: %s --device N --profile P --info FILE [options]\n"
        "  --device N         /dev/dlbN index\n"
        "  --cpu N            Pin to this CPU\n"
        "  --profile P        0=web  1=batch  2=stream  3=ramp\n"
        "  --duration-ms N    Active pipeline duration [2000]\n"
        "  --timeout-ms N     Drain deadline [10000]\n"
        "  --pad              Constant-occupancy mitigation mode\n"
        "  --info FILE        Write assigned queue IDs for the observer\n"
        "  --truth-csv FILE   Ground-truth occupancy log (optional)\n"
        "  --help\n", prog);
}

static int parse(int argc, char **argv, struct options *o)
{
    static const struct option opts[] = {
        {"device",      required_argument, NULL, 'd'},
        {"cpu",         required_argument, NULL, 'c'},
        {"profile",     required_argument, NULL, 'p'},
        {"duration-ms", required_argument, NULL, 'D'},
        {"timeout-ms",  required_argument, NULL, 't'},
        {"pad",         no_argument,       NULL, 'P'},
        {"info",        required_argument, NULL, 'i'},
        {"truth-csv",   required_argument, NULL, 'T'},
        {"help",        no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c;
    *o = (struct options){.device = -1, .cpu = -1, .profile = -1,
                          .duration_ms = 2000, .timeout_ms = 10000};
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        char *end;
        unsigned long n;
        switch (c) {
        case 'd':
            errno = 0; n = strtoul(optarg, &end, 10);
            if (errno || *end || n > (unsigned long)INT_MAX) return -1;
            o->device = (int)n;
            break;
        case 'c':
            errno = 0; n = strtoul(optarg, &end, 10);
            if (errno || *end || n > CPU_SETSIZE - 1) return -1;
            o->cpu = (int)n;
            break;
        case 'p':
            errno = 0; n = strtoul(optarg, &end, 10);
            if (errno || *end || n > 3) return -1;
            o->profile = (int)n;
            break;
        case 'D':
            errno = 0; n = strtoul(optarg, &end, 10);
            if (errno || *end || !n || n > 600000) return -1;
            o->duration_ms = (unsigned)n;
            break;
        case 't':
            errno = 0; n = strtoul(optarg, &end, 10);
            if (errno || *end || !n || n > 600000) return -1;
            o->timeout_ms = (unsigned)n;
            break;
        case 'P': o->pad = true; break;
        case 'i': o->info = optarg; break;
        case 'T': o->truth_csv = optarg; break;
        case 'h': usage(stdout, argv[0]); return 1;
        default: return -1;
        }
    }
    if (optind != argc || o->device < 0 || o->profile < 0 || !o->info)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    struct options o;
    struct bench b;
    struct sigaction sa = {0};
    int p, result = EXIT_SUCCESS;

    p = parse(argc, argv, &o);
    if (p > 0) return EXIT_SUCCESS;
    if (p < 0) { usage(stderr, argv[0]); return 2; }

    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL)) {
        perror("sigaction"); return EXIT_FAILURE;
    }

    if (o.cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(o.cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set)) {
            perror("sched_setaffinity"); return EXIT_FAILURE;
        }
    }

    if (build_domain(&b, &o)) { cleanup(&b); return EXIT_FAILURE; }
    if (write_info(&b, &o))   { cleanup(&b); return EXIT_FAILURE; }
    if (run_pipeline(&b, &o)) result = EXIT_FAILURE;
    if (cleanup(&b)) result = EXIT_FAILURE;
    if (result != EXIT_SUCCESS)
        fprintf(stderr, "realistic_victim: run incomplete\n");
    return result;
}
