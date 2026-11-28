/*
 * Intel libdlb ordered-queue probes for experiments 3 and 4 in EXPERIMENTS.md.
 * Linux, Intel DLB 2.0, libdlb 8.14.0 API.
 *
 *   gaps    Hold two events (0 and 4) of an eight-event batch, forward the
 *           other six, then close the gaps one at a time and record which
 *           results the consumer sees after each step.
 *   window  Hold event 0 on one worker port while a second worker port
 *           forwards every later event in receive order. Count how far each
 *           stage gets before the pipeline stops making progress, release
 *           event 0, and confirm that everything drains.
 *
 * Build against the same driver/library release as order_bench:
 *   cc -O2 -std=c11 -Wall -Wextra -Werror -I/path/to/libdlb reorder_bench.c \
 *      -L/path/to/libdlb -ldlb -pthread -o reorder_bench
 *
 * Both experiments allocate only this process's scheduling domain, send
 * synthetic integers, and reset only that domain. They read the device's
 * sequence-number allocation but never change it. The separate "set-sn"
 * action is the one exception: it changes a device-wide setting, so it has to
 * be requested by name and is never run as part of an experiment.
 *
 * What the stage counters mean (checked against the 8.14.0 sources):
 *   - dlb_send()/dlb_forward() return 1 when libdlb's software credit check
 *     passes. The enqueue itself is a MOVDIR64B write with no hardware status,
 *     so "accepted" means accepted by libdlb. A hardware drop would raise a
 *     domain alert, which fails the trial, or show up as a missing ID.
 *   - dlb_recv() on a worker port counts events the device scheduled to that
 *     port. This is the stage a sequence-number limit would stop.
 *   - The queue and port "inflight" values come from dlb_get_xstats(), which
 *     reads the device's own counters through the driver. Selector values are
 *     copied from driver/dlb2/uapi/linux/dlb2_user.h. On the physical function
 *     the queue and port IDs returned by libdlb are the hardware IDs the
 *     statistics call expects.
 *
 * Timings include host API calls, polling, and clock reads. They are not a
 * measurement of the device's internal latency.
 */
#define _GNU_SOURCE
#include <dlb.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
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
#error "reorder_bench requires Linux and a matching Intel libdlb SDK"
#endif

#define TAG 0xd1b0U
#define GAP_BATCH 8U
#define GAP_LATE 4U
#define MAX_WORKERS GAP_BATCH
#define MAX_TOTAL 2048U
#define HOLDER 0U
#define FORWARDER 1U
/* A trial needs `total` credits for the producer plus headroom for credits
 * that libdlb caches per port (32-credit batches; the consumer can keep 64). */
#define CREDIT_HEADROOM 96U

#define STAT_QUEUE_INFLIGHT_COUNT 0x10000U
#define STAT_QUEUE_INFLIGHT_LIMIT 0x10001U
#define STAT_QUEUE_WAITING_COUNT 0x10006U
#define STAT_PORT_INFLIGHT_COUNT 0x20003U

enum action { ACT_NONE, ACT_GAPS, ACT_WINDOW, ACT_SHOW_SN, ACT_SET_SN };

struct options {
    enum action action;
    int device, cpu, sn_group;
    unsigned trials, timeout_ms, credits, cq_depth, block, position;
    unsigned first_gap, window_us;
    unsigned total, stall_us, sequence_numbers;
    bool ordered, hold;
    const char *csv, *trials_csv;
};

struct bench {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t tx, sink, worker[MAX_WORKERS];
    int domain_id, in_queue, out_queue, tx_id, sink_id, worker_id[MAX_WORKERS];
    int sn_group;
    unsigned workers, ports, credits, cq_depth, history, sequence_numbers;
    bool ordered, combined, stats_ok;
    unsigned worker_owed[MAX_WORKERS], sink_owed;
    atomic_int alert;
};

struct gap_obs {
    uint64_t send_begin, send_end, input_recv;
    uint64_t forward_begin, forward_end, output_recv;
    unsigned send_retries, forward_retries, forward_rank, output_rank, phase, open_mask;
};

struct win_obs {
    uint64_t send_begin, send_end, worker_recv;
    uint64_t forward_begin, forward_end, output_recv;
    unsigned send_retries, forward_retries, output_rank;
    int worker_port;
};

struct win_state {
    struct win_obs *v;
    uint64_t base, deadline;
    unsigned total, next_send, sent, worker_recv, forwarded, sink_recv;
};

static volatile sig_atomic_t interrupted;

static void on_signal(int signo)
{
    (void)signo;
    interrupted = 1;
}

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
        perror("clock_gettime(CLOCK_MONOTONIC_RAW)");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int api_error(const char *operation)
{
    fprintf(stderr, "%s: %s\n", operation, strerror(errno));
    return -1;
}

static int active(struct bench *b, uint64_t deadline, const char *operation)
{
    if (interrupted) {
        fprintf(stderr, "Interrupted during %s\n", operation);
        return -1;
    }
    if (atomic_load(&b->alert)) {
        fprintf(stderr, "DLB domain alert during %s (alert id %d)\n",
                operation, atomic_load(&b->alert) - 1);
        return -1;
    }
    if (now_ns() >= deadline) {
        fprintf(stderr, "Trial deadline exceeded during %s\n", operation);
        return -1;
    }
    return 0;
}

static int numeric(const char *s, unsigned max, unsigned *value)
{
    char *end;
    unsigned long n;
    if (!s || s[0] < '0' || s[0] > '9')
        return -1;
    errno = 0;
    n = strtoul(s, &end, 10);
    if (errno || *end || n > max)
        return -1;
    *value = (unsigned)n;
    return 0;
}

static bool power_of_two(unsigned n)
{
    return n && (n & (n - 1)) == 0;
}

static void usage(FILE *out, const char *program)
{
    fprintf(out,
        "Usage: %s --experiment NAME --device N [options]\n"
        "  --experiment NAME  gaps, window, show-sn, or set-sn\n"
        "  --device N         Explicit /dev/dlbN; no device auto-selection\n"
        "Options for gaps and window:\n"
        "  --mode MODE        ordered or unordered (required)\n"
        "  --csv NEW.csv      Per-event output file (required; refuses to overwrite)\n"
        "  --trials N         Trials, 1..1000 [15]\n"
        "  --cpu N            Pin the orchestration thread to an allowed CPU\n"
        "  --timeout-ms N     Deadline per trial, 1..10000 [1000]\n"
        "  --sn-group G       Sequence-number group 0 or 1 [first with a free slot]\n"
        "  --credits N        Load-balanced credits for the domain [64 per port]\n"
        "  --cq-depth N       Consumer queue depth per port, power of two 8..1024 [8]\n"
        "                     Each port gets twice this many history-list entries\n"
        "  --block N, --position N   Labels copied into the CSV [0]\n"
        "Options for gaps (eight events; events 0 and 4 are held):\n"
        "  --first-gap ID     Held event to forward first, 0 or 4 [0]\n"
        "  --window-us N      Observation window after each step, 1..1000000 [20]\n"
        "Options for window (event 0 is held on its own worker port):\n"
        "  --trials-csv NEW.csv  Per-trial output file (required)\n"
        "  --total N          Events offered per trial including event 0, 2..%u [64]\n"
        "  --event0 WHEN      hold or immediate [hold]\n"
        "  --stall-us N       No-progress interval that ends the observation,\n"
        "                     1..5000000 [200]\n"
        "Options for set-sn (changes a DEVICE-WIDE setting; not part of any experiment):\n"
        "  --sn-group G --sequence-numbers N   N is 64, 128, 256, 512, or 1024\n"
        "  --help             Print this help without opening hardware\n"
        "Experiments use only this process's synthetic events and scheduling domain.\n"
        "Output timestamps are CLOCK_MONOTONIC_RAW nanoseconds from the trial start.\n",
        program, MAX_TOTAL);
}

static int parse(int argc, char **argv, struct options *o)
{
    static const struct option opts[] = {
        {"experiment", required_argument, NULL, 'e'},
        {"device", required_argument, NULL, 'd'},
        {"csv", required_argument, NULL, 'o'},
        {"trials-csv", required_argument, NULL, 'O'},
        {"mode", required_argument, NULL, 'm'},
        {"trials", required_argument, NULL, 'n'},
        {"cpu", required_argument, NULL, 'c'},
        {"timeout-ms", required_argument, NULL, 't'},
        {"sn-group", required_argument, NULL, 'g'},
        {"credits", required_argument, NULL, 'r'},
        {"cq-depth", required_argument, NULL, 'q'},
        {"block", required_argument, NULL, 'b'},
        {"position", required_argument, NULL, 'p'},
        {"first-gap", required_argument, NULL, 'f'},
        {"window-us", required_argument, NULL, 'w'},
        {"total", required_argument, NULL, 'N'},
        {"event0", required_argument, NULL, 'z'},
        {"stall-us", required_argument, NULL, 's'},
        {"sequence-numbers", required_argument, NULL, 'S'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c;
    unsigned n;
    bool mode_given = false;
    *o = (struct options){.device = -1, .cpu = -1, .sn_group = -1, .trials = 15,
                          .timeout_ms = 1000, .cq_depth = 8, .window_us = 20,
                          .total = 64, .stall_us = 200, .hold = true};
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'e':
            if (!strcmp(optarg, "gaps")) o->action = ACT_GAPS;
            else if (!strcmp(optarg, "window")) o->action = ACT_WINDOW;
            else if (!strcmp(optarg, "show-sn")) o->action = ACT_SHOW_SN;
            else if (!strcmp(optarg, "set-sn")) o->action = ACT_SET_SN;
            else return -1;
            break;
        case 'd':
            if (numeric(optarg, INT_MAX, &n)) return -1;
            o->device = (int)n;
            break;
        case 'o': o->csv = optarg; break;
        case 'O': o->trials_csv = optarg; break;
        case 'm':
            if (strcmp(optarg, "ordered") && strcmp(optarg, "unordered")) return -1;
            o->ordered = !strcmp(optarg, "ordered");
            mode_given = true;
            break;
        case 'n':
            if (numeric(optarg, 1000, &o->trials) || !o->trials) return -1;
            break;
        case 'c':
            if (numeric(optarg, CPU_SETSIZE - 1, &n)) return -1;
            o->cpu = (int)n;
            break;
        case 't':
            if (numeric(optarg, 10000, &o->timeout_ms) || !o->timeout_ms) return -1;
            break;
        case 'g':
            if (numeric(optarg, 1, &n)) return -1;
            o->sn_group = (int)n;
            break;
        case 'r':
            if (numeric(optarg, 8192, &o->credits) || !o->credits) return -1;
            break;
        case 'q':
            if (numeric(optarg, 1024, &o->cq_depth) || o->cq_depth < 8 ||
                !power_of_two(o->cq_depth)) return -1;
            break;
        case 'b':
            if (numeric(optarg, 1000000, &o->block)) return -1;
            break;
        case 'p':
            if (numeric(optarg, 1000000, &o->position)) return -1;
            break;
        case 'f':
            if (numeric(optarg, GAP_LATE, &o->first_gap) ||
                (o->first_gap != 0 && o->first_gap != GAP_LATE)) return -1;
            break;
        case 'w':
            if (numeric(optarg, 1000000, &o->window_us) || !o->window_us) return -1;
            break;
        case 'N':
            if (numeric(optarg, MAX_TOTAL, &o->total) || o->total < 2) return -1;
            break;
        case 'z':
            if (strcmp(optarg, "hold") && strcmp(optarg, "immediate")) return -1;
            o->hold = !strcmp(optarg, "hold");
            break;
        case 's':
            if (numeric(optarg, 5000000, &o->stall_us) || !o->stall_us) return -1;
            break;
        case 'S':
            if (numeric(optarg, 1024, &o->sequence_numbers) ||
                o->sequence_numbers < 64 || !power_of_two(o->sequence_numbers)) return -1;
            break;
        case 'h': usage(stdout, argv[0]); return 1;
        default: return -1;
        }
    }
    if (optind != argc || o->action == ACT_NONE || o->device < 0)
        return -1;
    if (o->action == ACT_SET_SN)
        return (o->sn_group < 0 || !o->sequence_numbers) ? -1 : 0;
    if (o->action == ACT_SHOW_SN)
        return 0;
    if (!mode_given || !o->csv || !*o->csv)
        return -1;
    if (o->action == ACT_WINDOW && (!o->trials_csv || !*o->trials_csv))
        return -1;
    if ((uint64_t)o->window_us * 2 >= (uint64_t)o->timeout_ms * 1000 ||
        (uint64_t)o->stall_us >= (uint64_t)o->timeout_ms * 1000)
        return -1;
    return 0;
}

/* Read one device counter through the driver; -1 when unavailable. */
static int64_t counter(struct bench *b, uint32_t selector, int id, uint64_t mask)
{
    uint64_t value = 0;
    if (!b->stats_ok || id < 0)
        return -1;
    if (dlb_get_xstats(b->dev, selector, (uint32_t)id, &value)) {
        fprintf(stderr, "dlb_get_xstats failed (%s); device counters disabled\n",
                strerror(errno));
        b->stats_ok = false;
        return -1;
    }
    return (int64_t)(value & mask);
}

static int make_port(struct bench *b, int pool, int dir_pool,
                     dlb_port_hdl_t *handle, int *id)
{
    dlb_create_port_t p = {0};
    p.cq_depth = (uint16_t)b->cq_depth;
    p.num_ldb_event_state_entries = b->history;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    if (b->combined) {
        p.credit_pool_id = (uint32_t)pool;
    } else {
        p.ldb_credit_pool_id = (uint32_t)pool;
        p.dir_credit_pool_id = (uint32_t)dir_pool;
    }
    *id = dlb_create_ldb_port(b->domain, &p);
    if (*id < 0) return api_error("dlb_create_ldb_port");
    *handle = dlb_attach_ldb_port(b->domain, *id);
    return *handle ? 0 : api_error("dlb_attach_ldb_port");
}

static int setup(struct bench *b, const struct options *o)
{
    dlb_dev_cap_t cap = {0};
    dlb_resources_t r = {0};
    dlb_create_sched_domain_t d = {0};
    dlb_create_ldb_queue_t q = {0};
    unsigned i, alloc[2] = {0, 0};
    int group = -1, pool, dir_pool = -1;

    memset(b, 0, sizeof(*b));
    atomic_init(&b->alert, 0);
    b->domain_id = b->in_queue = b->out_queue = b->tx_id = b->sink_id = -1;
    b->sn_group = -1;
    b->ordered = o->ordered;
    b->workers = o->action == ACT_GAPS ? GAP_BATCH : 2U;
    b->ports = b->workers + 2U;
    b->cq_depth = o->cq_depth;
    b->history = 2U * o->cq_depth;
    /* Same modest fixed allocation rule as order_bench unless overridden. */
    b->credits = o->credits ? o->credits : 64U * b->ports;
    if (o->action == ACT_WINDOW && b->credits < o->total + CREDIT_HEADROOM) {
        fprintf(stderr, "Need at least total + %u credits (%u) so the held event can "
                "always be forwarded; have %u\n", CREDIT_HEADROOM,
                o->total + CREDIT_HEADROOM, b->credits);
        return -1;
    }
    if (dlb_open(o->device, &b->dev)) return api_error("dlb_open");
    b->stats_ok = true;
    if (dlb_get_dev_capabilities(b->dev, &cap))
        return api_error("dlb_get_dev_capabilities");
    if (dlb_get_num_resources(b->dev, &r))
        return api_error("dlb_get_num_resources");
    b->combined = cap.combined_credits;
    if (!r.num_sched_domains || r.num_ldb_queues < 2 || r.num_ldb_ports < b->ports ||
        r.max_contiguous_ldb_event_state_entries < b->ports * b->history) {
        fprintf(stderr, "Insufficient available domain/queue/port/history resources\n");
        return -1;
    }
    if (b->combined) {
        if (!r.num_credit_pools || r.num_credits < b->credits) {
            fprintf(stderr, "Insufficient combined credits\n"); return -1;
        }
        d.num_credit_pools = 1;
        d.num_credits = b->credits;
    } else {
        if (!r.num_ldb_credit_pools || !r.num_dir_credit_pools ||
            r.max_contiguous_ldb_credits < b->credits ||
            r.max_contiguous_dir_credits < 64) {
            fprintf(stderr, "Insufficient credit pools/credits\n"); return -1;
        }
        d.num_ldb_credit_pools = d.num_dir_credit_pools = 1;
        d.num_ldb_credits = b->credits;
        /* libdlb ports name both pools, even though only LDB traffic is sent. */
        d.num_dir_credits = 64;
    }
    for (i = 0; i < 2; ++i) {
        if (dlb_get_ldb_sequence_number_allocation(b->dev, i, &alloc[i]))
            return api_error("dlb_get_ldb_sequence_number_allocation");
    }
    if (b->ordered) {
        for (i = 0; i < 2; ++i) {
            if (o->sn_group >= 0 && (unsigned)o->sn_group != i) continue;
            if (!r.num_sn_slots[i]) continue;
            if (alloc[i] >= 32 && alloc[i] <= 1024 && power_of_two(alloc[i]) &&
                (o->action != ACT_GAPS || alloc[i] >= GAP_BATCH)) {
                group = (int)i;
                break;
            }
        }
        if (group < 0) {
            fprintf(stderr, "No usable sequence-number group has an available slot\n");
            return -1;
        }
        d.num_sn_slots[group] = 1;
        b->sn_group = group;
        b->sequence_numbers = alloc[group];
    }
    d.num_ldb_queues = 2;
    d.num_ldb_ports = b->ports;
    d.num_ldb_event_state_entries = b->ports * b->history;
    b->domain_id = dlb_create_sched_domain(b->dev, &d);
    if (b->domain_id < 0) return api_error("dlb_create_sched_domain");
    b->domain = dlb_attach_sched_domain(b->dev, b->domain_id);
    if (!b->domain) return api_error("dlb_attach_sched_domain");
    pool = b->combined ? dlb_create_credit_pool(b->domain, (int)b->credits) :
                        dlb_create_ldb_credit_pool(b->domain, (int)b->credits);
    if (pool < 0) return api_error("create credit pool");
    if (!b->combined) {
        dir_pool = dlb_create_dir_credit_pool(b->domain, 64);
        if (dir_pool < 0) return api_error("dlb_create_dir_credit_pool");
    }
    q.num_sequence_numbers = b->sequence_numbers;
    b->in_queue = dlb_create_ldb_queue(b->domain, &q);
    if (b->in_queue < 0) return api_error("create input queue");
    q.num_sequence_numbers = 0;
    b->out_queue = dlb_create_ldb_queue(b->domain, &q);
    if (b->out_queue < 0) return api_error("create output queue");
    if (make_port(b, pool, dir_pool, &b->tx, &b->tx_id) ||
        make_port(b, pool, dir_pool, &b->sink, &b->sink_id)) return -1;
    if (dlb_link_queue(b->sink, b->out_queue, 0))
        return api_error("link output queue");
    for (i = 0; i < b->workers; ++i) {
        if (make_port(b, pool, dir_pool, &b->worker[i], &b->worker_id[i])) return -1;
        if (dlb_link_queue(b->worker[i], b->in_queue, 0))
            return api_error("link input queue");
    }
    if (dlb_launch_domain_alert_thread(b->domain, on_alert, b))
        return api_error("dlb_launch_domain_alert_thread");
    if (dlb_start_sched_domain(b->domain))
        return api_error("dlb_start_sched_domain");
    for (i = 0; i < b->workers; ++i) {
        if (dlb_disable_port_sched(b->worker[i]))
            return api_error("disable worker scheduling");
    }
    fprintf(stderr,
        "experiment=%s mode=%s device=/dev/dlb%d domain=%d ports=%u workers=%u "
        "cq_depth=%u history_per_port=%u ldb_or_combined_credits=%u combined=%u "
        "sn_group=%d seq_numbers=%u group0_sns=%u group1_sns=%u in_queue=%d "
        "out_queue=%d in_queue_inflight_limit=%" PRId64 " out_queue_inflight_limit=%" PRId64,
        o->action == ACT_GAPS ? "gaps" : "window", b->ordered ? "ordered" : "unordered",
        o->device, b->domain_id, b->ports, b->workers, b->cq_depth, b->history,
        b->credits, (unsigned)b->combined, b->sn_group, b->sequence_numbers,
        alloc[0], alloc[1], b->in_queue, b->out_queue,
        counter(b, STAT_QUEUE_INFLIGHT_LIMIT, b->in_queue, 0xfff),
        counter(b, STAT_QUEUE_INFLIGHT_LIMIT, b->out_queue, 0xfff));
    if (o->action == ACT_GAPS)
        fprintf(stderr, " first_gap=%u window_us=%u\n", o->first_gap, o->window_us);
    else
        fprintf(stderr, " total=%u event0=%s stall_us=%u\n", o->total,
                o->hold ? "hold" : "immediate", o->stall_us);
    return 0;
}

static int cleanup(struct bench *b)
{
    unsigned i;
    int failed = 0;
    /* Release only events this process actually received and still owes. */
    for (i = 0; i < b->workers; ++i) {
        if (!b->worker[i]) continue;
        if (b->worker_owed[i] && dlb_release(b->worker[i], b->worker_owed[i]) < 0)
            failed = api_error("cleanup release worker");
        if (dlb_detach_port(b->worker[i])) failed = api_error("detach worker");
        b->worker[i] = NULL;
    }
    if (b->sink) {
        if (b->sink_owed && dlb_release(b->sink, b->sink_owed) < 0)
            failed = api_error("cleanup release sink");
        if (dlb_detach_port(b->sink)) failed = api_error("detach sink");
        b->sink = NULL;
    }
    if (b->tx) {
        if (dlb_detach_port(b->tx)) failed = api_error("detach producer");
        b->tx = NULL;
    }
    if (b->domain) {
        if (dlb_detach_sched_domain(b->domain)) failed = api_error("detach domain");
        b->domain = NULL;
    }
    /* Reset only the domain ID created above, never the device. */
    if (b->domain_id >= 0 && b->dev) {
        if (dlb_reset_sched_domain(b->dev, b->domain_id))
            failed = api_error("reset own domain");
        b->domain_id = -1;
    }
    if (b->dev) {
        if (dlb_close(b->dev)) failed = api_error("dlb_close");
        b->dev = NULL;
    }
    return failed;
}

static int send_one(struct bench *b, dlb_port_hdl_t port, dlb_event_t *event,
                    bool forward, uint64_t deadline, unsigned *retries)
{
    for (;;) {
        int n;
        if (active(b, deadline, forward ? "forward" : "send")) return -1;
        n = forward ? dlb_forward(port, 1, event) : dlb_send(port, 1, event);
        if (n < 0) return api_error(forward ? "dlb_forward" : "dlb_send");
        if (n == 1) return 0;
        if (n != 0) { fprintf(stderr, "Unexpected enqueue count %d\n", n); return -1; }
        ++*retries;
        if ((*retries & 255U) == 0) sched_yield();
    }
}

static int recv_one(struct bench *b, dlb_port_hdl_t port, dlb_event_t *event,
                    uint64_t deadline, unsigned *owed)
{
    unsigned polls = 0;
    for (;;) {
        int n;
        if (active(b, deadline, "receive")) return -1;
        n = dlb_recv(port, 1, false, event);
        if (n < 0) return api_error("dlb_recv");
        if (n == 1) {
            ++*owed;
            if (event->recv.error) {
                fprintf(stderr, "Hardware set the received event error bit\n");
                return -1;
            }
            return 0;
        }
        if (n != 0) { fprintf(stderr, "Unexpected receive count %d\n", n); return -1; }
        if ((++polls & 255U) == 0) sched_yield();
    }
}

static int empty_sink(struct bench *b)
{
    dlb_event_t e;
    int n = dlb_recv(b->sink, 1, false, &e);
    if (n < 0) return api_error("check empty output queue");
    if (n) {
        b->sink_owed += (unsigned)n;
        fprintf(stderr, "Unexpected extra/stale output event\n");
        return -1;
    }
    return 0;
}

static void input_event(struct bench *b, dlb_event_t *e, uint64_t id)
{
    memset(e, 0, sizeof(*e));
    e->send.udata64 = id;
    e->send.udata16 = TAG;
    e->send.queue_id = (uint8_t)b->in_queue;
    e->send.sched_type = b->ordered ? SCHED_ORDERED : SCHED_UNORDERED;
}

static void output_event(struct bench *b, dlb_event_t *e, uint64_t id)
{
    memset(e, 0, sizeof(*e));
    e->send.udata64 = id;
    e->send.udata16 = TAG;
    e->send.queue_id = (uint8_t)b->out_queue;
    e->send.sched_type = SCHED_UNORDERED;
}

static bool input_matches(struct bench *b, const dlb_event_t *e, uint64_t id)
{
    return !e->recv.error && e->recv.udata64 == id && e->recv.udata16 == TAG &&
           e->recv.queue_id == b->in_queue &&
           e->recv.sched_type == (b->ordered ? SCHED_ORDERED : SCHED_UNORDERED);
}

static bool output_valid(struct bench *b, const dlb_event_t *e, uint64_t base,
                         unsigned count)
{
    return !e->recv.error && e->recv.udata64 >= base &&
           e->recv.udata64 < base + count && e->recv.udata16 == TAG &&
           e->recv.queue_id == b->out_queue && e->recv.sched_type == SCHED_UNORDERED;
}

/* ------------------------------------------------------------------ gaps */

static const char *open_gaps(unsigned mask)
{
    static const char *names[] = {"none", "0", "4", "0+4"};
    return names[mask & 3U];
}

static int gap_forward(struct bench *b, struct gap_obs *v, uint64_t base, unsigned i,
                       unsigned *forward_rank, uint64_t deadline)
{
    dlb_event_t e;
    output_event(b, &e, base + i);
    v[i].forward_rank = (*forward_rank)++;
    v[i].forward_begin = now_ns();
    if (send_one(b, b->worker[i], &e, true, deadline, &v[i].forward_retries))
        return -1;
    --b->worker_owed[i];
    v[i].forward_end = now_ns();
    return 0;
}

static int gap_record(struct bench *b, dlb_event_t *e, struct gap_obs *v, uint64_t base,
                      unsigned rank, unsigned phase, unsigned mask)
{
    unsigned i;
    if (!output_valid(b, e, base, GAP_BATCH)) {
        fprintf(stderr, "Output event payload/queue/scheduling mismatch\n");
        return -1;
    }
    i = (unsigned)(e->recv.udata64 - base);
    if (v[i].output_recv || !v[i].forward_end) {
        fprintf(stderr, "Duplicate output event or event received before forwarding\n");
        return -1;
    }
    v[i].output_recv = now_ns();
    v[i].output_rank = rank;
    v[i].phase = phase;
    v[i].open_mask = mask;
    if (dlb_release(b->sink, 1) != 1) return api_error("dlb_release sink");
    --b->sink_owed;
    return 0;
}

/* Poll the consumer until `stop`, labelling everything that arrives. */
static int gap_poll(struct bench *b, struct gap_obs *v, uint64_t base, unsigned *rank,
                    unsigned phase, unsigned mask, uint64_t stop, uint64_t deadline)
{
    dlb_event_t e;
    while (now_ns() < stop) {
        int n;
        if (active(b, deadline, "poll output during a hold")) return -1;
        n = dlb_recv(b->sink, 1, false, &e);
        if (n < 0) return api_error("poll output during a hold");
        if (!n) continue;
        ++b->sink_owed;
        if (gap_record(b, &e, v, base, *rank, phase, mask)) return -1;
        ++*rank;
    }
    return 0;
}

static int gap_trial(struct bench *b, const struct options *o, unsigned t, FILE *csv)
{
    struct gap_obs v[GAP_BATCH] = {0};
    dlb_event_t e;
    uint64_t origin = now_ns(), base = (uint64_t)t * GAP_BATCH;
    uint64_t deadline = origin + (uint64_t)o->timeout_ms * UINT64_C(1000000);
    uint64_t window = (uint64_t)o->window_us * UINT64_C(1000);
    uint64_t begin, window1, window2;
    int64_t inflight1, inflight2, inflight3;
    unsigned first = o->first_gap, second = first ? 0U : GAP_LATE;
    unsigned i, k, forward_rank = 0, rank = 0;
    int cpu_begin = sched_getcpu(), cpu_end;
    bool matches = true;

    if (empty_sink(b)) return -1;
    /* One event per worker port, exactly as order_bench seeds them. */
    for (i = 0; i < GAP_BATCH; ++i) {
        if (active(b, deadline, "seed worker")) return -1;
        if (dlb_enable_port_sched(b->worker[i]))
            return api_error("enable worker scheduling");
        input_event(b, &e, base + i);
        v[i].send_begin = now_ns();
        if (send_one(b, b->tx, &e, false, deadline, &v[i].send_retries)) return -1;
        v[i].send_end = now_ns();
        if (recv_one(b, b->worker[i], &e, deadline, &b->worker_owed[i])) return -1;
        v[i].input_recv = now_ns();
        if (!input_matches(b, &e, base + i)) {
            fprintf(stderr, "Input event payload/queue/scheduling mismatch\n");
            return -1;
        }
        if (dlb_disable_port_sched(b->worker[i]))
            return api_error("disable worker scheduling");
    }
    /* Step 1: forward the six events that are not gaps, newest first. */
    for (k = GAP_BATCH; k-- > 0;) {
        if (k == 0 || k == GAP_LATE) continue;
        if (gap_forward(b, v, base, k, &forward_rank, deadline)) return -1;
    }
    begin = now_ns();
    if (gap_poll(b, v, base, &rank, 1, 3, begin + window, deadline)) return -1;
    window1 = now_ns() - begin;
    inflight1 = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->in_queue, 0xfff);
    /* Step 2: close one gap while the other stays open. */
    if (gap_forward(b, v, base, first, &forward_rank, deadline)) return -1;
    begin = now_ns();
    if (gap_poll(b, v, base, &rank, 2, second ? 2U : 1U, begin + window, deadline))
        return -1;
    window2 = now_ns() - begin;
    inflight2 = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->in_queue, 0xfff);
    /* Step 3: close the remaining gap and drain. */
    if (gap_forward(b, v, base, second, &forward_rank, deadline)) return -1;
    for (; rank < GAP_BATCH; ++rank) {
        if (recv_one(b, b->sink, &e, deadline, &b->sink_owed)) return -1;
        if (gap_record(b, &e, v, base, rank, 3, 0)) return -1;
    }
    inflight3 = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->in_queue, 0xfff);
    if (empty_sink(b) || active(b, deadline, "finish trial")) return -1;
    cpu_end = sched_getcpu();
    for (i = 0; i < GAP_BATCH; ++i)
        if (v[i].output_rank != i) matches = false;
    for (i = 0; i < GAP_BATCH; ++i) {
        if (fprintf(csv,
            "gaps,%u,%u,%u,%s,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u,%s,%d,%d,"
            "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
            ",%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
            ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%u\n",
            o->block, o->position, t, b->ordered ? "ordered" : "unordered", o->device,
            b->domain_id, b->sn_group, b->sequence_numbers, b->credits, b->cq_depth,
            GAP_BATCH, first, second, o->window_us, i, b->worker_id[i],
            v[i].forward_rank, v[i].output_rank, v[i].phase, open_gaps(v[i].open_mask),
            cpu_begin, cpu_end, v[i].send_begin - origin, v[i].send_end - origin,
            v[i].input_recv - origin, v[i].forward_begin - origin,
            v[i].forward_end - origin, v[i].output_recv - origin,
            v[i].send_retries, v[i].forward_retries, v[first].forward_end - origin,
            v[second].forward_end - origin, window1, window2,
            inflight1, inflight2, inflight3, (unsigned)matches) < 0)
            return api_error("write CSV");
    }
    if (fflush(csv)) return api_error("flush CSV");
    if (b->ordered && !matches) {
        fprintf(stderr, "Ordered output did not restore input order; trial %u is invalid\n", t);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- window */

static int win_forward(struct bench *b, struct win_state *s, unsigned worker, unsigned i)
{
    dlb_event_t e;
    output_event(b, &e, s->base + i);
    s->v[i].forward_begin = now_ns();
    if (send_one(b, b->worker[worker], &e, true, s->deadline, &s->v[i].forward_retries))
        return -1;
    --b->worker_owed[worker];
    s->v[i].forward_end = now_ns();
    ++s->forwarded;
    return 0;
}

/*
 * One non-blocking pass over the producer, the forwarding worker, and the
 * consumer. Returns 1 if any stage advanced, 0 if none did, -1 on error.
 */
static int pump(struct bench *b, struct win_state *s)
{
    dlb_event_t e;
    int n, progress = 0;

    if (s->next_send < s->total) {
        struct win_obs *o = &s->v[s->next_send];
        input_event(b, &e, s->base + s->next_send);
        if (!o->send_begin) o->send_begin = now_ns();
        n = dlb_send(b->tx, 1, &e);
        if (n < 0) return api_error("dlb_send");
        if (n == 1) {
            o->send_end = now_ns();
            ++s->sent;
            ++s->next_send;
            progress = 1;
        } else {
            ++o->send_retries;
        }
    }
    n = dlb_recv(b->worker[FORWARDER], 1, false, &e);
    if (n < 0) return api_error("dlb_recv worker");
    if (n == 1) {
        uint64_t when = now_ns(), id = e.recv.udata64;
        unsigned i;
        ++b->worker_owed[FORWARDER];
        if (id <= s->base || id >= s->base + s->total || !input_matches(b, &e, id)) {
            fprintf(stderr, "Input event payload/queue/scheduling mismatch\n");
            return -1;
        }
        i = (unsigned)(id - s->base);
        if (s->v[i].worker_recv || !s->v[i].send_end) {
            fprintf(stderr, "Duplicate input event or event received before it was sent\n");
            return -1;
        }
        s->v[i].worker_recv = when;
        s->v[i].worker_port = b->worker_id[FORWARDER];
        ++s->worker_recv;
        /* Forward in receive order: one outstanding event on this port. */
        if (win_forward(b, s, FORWARDER, i)) return -1;
        progress = 1;
    }
    n = dlb_recv(b->sink, 1, false, &e);
    if (n < 0) return api_error("dlb_recv consumer");
    if (n == 1) {
        unsigned i;
        ++b->sink_owed;
        if (!output_valid(b, &e, s->base, s->total)) {
            fprintf(stderr, "Output event payload/queue/scheduling mismatch\n");
            return -1;
        }
        i = (unsigned)(e.recv.udata64 - s->base);
        if (s->v[i].output_recv || !s->v[i].forward_end) {
            fprintf(stderr, "Duplicate output event or event received before forwarding\n");
            return -1;
        }
        s->v[i].output_recv = now_ns();
        s->v[i].output_rank = s->sink_recv++;
        if (dlb_release(b->sink, 1) != 1) return api_error("dlb_release sink");
        --b->sink_owed;
        progress = 1;
    }
    return progress;
}

static int win_trial(struct bench *b, const struct options *o, unsigned t,
                     struct win_obs *v, FILE *csv, FILE *tcsv)
{
    struct win_state s = {0};
    dlb_event_t e;
    uint64_t origin = now_ns(), last, plateau, snapshot, done;
    uint64_t stall = (uint64_t)o->stall_us * UINT64_C(1000);
    uint64_t release_begin = 0, release_end = 0, first_after = 0;
    int64_t in_inflight, in_waiting, out_inflight, out_waiting, hold_inflight;
    int64_t fwd_inflight, end_inflight, end_waiting;
    unsigned i, snap_sent, snap_worker, snap_forwarded, snap_sink;
    unsigned snap_send_retries = 0, snap_forward_retries = 0;
    unsigned send_retries = 0, forward_retries = 0;
    int cpu_begin = sched_getcpu(), cpu_end;
    bool matches = true;

    memset(v, 0, sizeof(*v) * o->total);
    s.v = v;
    s.total = o->total;
    s.base = (uint64_t)t * o->total;
    s.deadline = origin + (uint64_t)o->timeout_ms * UINT64_C(1000000);
    if (empty_sink(b)) return -1;

    /* Event 0 goes to the holding worker, the only port scheduled right now. */
    if (dlb_enable_port_sched(b->worker[HOLDER]))
        return api_error("enable holding worker");
    input_event(b, &e, s.base);
    v[0].send_begin = now_ns();
    if (send_one(b, b->tx, &e, false, s.deadline, &v[0].send_retries)) return -1;
    v[0].send_end = now_ns();
    if (recv_one(b, b->worker[HOLDER], &e, s.deadline, &b->worker_owed[HOLDER])) return -1;
    v[0].worker_recv = now_ns();
    v[0].worker_port = b->worker_id[HOLDER];
    if (!input_matches(b, &e, s.base)) {
        fprintf(stderr, "Input event payload/queue/scheduling mismatch\n");
        return -1;
    }
    /* Keep later events out of the holding port's consumer queue. */
    if (dlb_disable_port_sched(b->worker[HOLDER]))
        return api_error("disable holding worker");
    s.next_send = s.sent = s.worker_recv = 1;
    if (!o->hold && win_forward(b, &s, HOLDER, 0)) return -1;
    if (dlb_enable_port_sched(b->worker[FORWARDER]))
        return api_error("enable forwarding worker");

    /* Offer the later events and run until no stage advances for `stall`. */
    last = now_ns();
    for (;;) {
        int p;
        if (active(b, s.deadline, "observation before release")) return -1;
        p = pump(b, &s);
        if (p < 0) return -1;
        if (p) { last = now_ns(); continue; }
        if (now_ns() - last >= stall) break;
    }
    plateau = last;
    snapshot = now_ns();
    snap_sent = s.sent;
    snap_worker = s.worker_recv;
    snap_forwarded = s.forwarded;
    snap_sink = s.sink_recv;
    for (i = 0; i < o->total; ++i) {
        snap_send_retries += v[i].send_retries;
        snap_forward_retries += v[i].forward_retries;
    }
    in_inflight = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->in_queue, 0xfff);
    in_waiting = counter(b, STAT_QUEUE_WAITING_COUNT, b->in_queue, 0x3fff);
    out_inflight = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->out_queue, 0xfff);
    out_waiting = counter(b, STAT_QUEUE_WAITING_COUNT, b->out_queue, 0x3fff);
    hold_inflight = counter(b, STAT_PORT_INFLIGHT_COUNT, b->worker_id[HOLDER], 0xfff);
    fwd_inflight = counter(b, STAT_PORT_INFLIGHT_COUNT, b->worker_id[FORWARDER], 0xfff);

    if (o->hold) {
        release_begin = now_ns();
        if (win_forward(b, &s, HOLDER, 0)) return -1;
        release_end = v[0].forward_end;
    }
    while (s.sink_recv < s.total) {
        if (active(b, s.deadline, "drain after release")) return -1;
        if (pump(b, &s) < 0) return -1;
    }
    done = now_ns();
    end_inflight = counter(b, STAT_QUEUE_INFLIGHT_COUNT, b->in_queue, 0xfff);
    end_waiting = counter(b, STAT_QUEUE_WAITING_COUNT, b->in_queue, 0x3fff);
    if (dlb_disable_port_sched(b->worker[FORWARDER]))
        return api_error("disable forwarding worker");
    if (empty_sink(b) || active(b, s.deadline, "finish trial")) return -1;
    cpu_end = sched_getcpu();

    for (i = 0; i < o->total; ++i) {
        if (v[i].output_rank != i) matches = false;
        send_retries += v[i].send_retries;
        forward_retries += v[i].forward_retries;
        if (o->hold && v[i].output_recv >= release_end &&
            (!first_after || v[i].output_recv < first_after))
            first_after = v[i].output_recv;
    }
    if (fprintf(tcsv,
        "window,%u,%u,%u,%s,%s,%d,%d,%d,%u,%u,%u,%u,%u,%u,%d,%d,"
        "%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%u,%u,%u,%u,"
        "%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64
        ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRId64 ",%" PRId64 ",%u\n",
        o->block, o->position, t, b->ordered ? "ordered" : "unordered",
        o->hold ? "hold" : "immediate", o->device, b->domain_id, b->sn_group,
        b->sequence_numbers, b->credits, b->cq_depth, b->history, o->total, o->stall_us,
        cpu_begin, cpu_end, plateau - origin, snapshot - origin, snap_sent, snap_worker,
        snap_forwarded, snap_sink, snap_forwarded - snap_sink, snap_send_retries,
        snap_forward_retries, send_retries, forward_retries, in_inflight, in_waiting,
        out_inflight, out_waiting, hold_inflight, fwd_inflight,
        o->hold ? release_begin - origin : 0, o->hold ? release_end - origin : 0,
        first_after ? first_after - origin : 0, done - origin, end_inflight,
        end_waiting, (unsigned)matches) < 0)
        return api_error("write trial CSV");
    for (i = 0; i < o->total; ++i) {
        if (fprintf(csv,
            "window,%u,%u,%u,%s,%s,%u,%u,%d,%u,%" PRIu64 ",%" PRIu64 ",%u,%" PRIu64
            ",%" PRIu64 ",%" PRIu64 ",%u,%" PRIu64 "\n",
            o->block, o->position, t, b->ordered ? "ordered" : "unordered",
            o->hold ? "hold" : "immediate", o->total, i, v[i].worker_port,
            v[i].output_rank, v[i].send_begin - origin, v[i].send_end - origin,
            v[i].send_retries, v[i].worker_recv - origin, v[i].forward_begin - origin,
            v[i].forward_end - origin, v[i].forward_retries,
            v[i].output_recv - origin) < 0)
            return api_error("write CSV");
    }
    if (fflush(csv) || fflush(tcsv)) return api_error("flush CSV");
    if (b->ordered && !matches) {
        fprintf(stderr, "Ordered output did not restore input order; trial %u is invalid\n", t);
        return -1;
    }
    return 0;
}

/* --------------------------------------------- sequence-number group tool */

static int sn_tool(const struct options *o)
{
    dlb_hdl_t dev;
    unsigned i, value = 0, used = 0;
    int result = 0;

    if (dlb_open(o->device, &dev)) return api_error("dlb_open");
    if (o->action == ACT_SET_SN) {
        fprintf(stderr, "Changing a device-wide setting: group %d to %u sequence "
                "numbers per queue\n", o->sn_group, o->sequence_numbers);
        if (dlb_set_ldb_sequence_number_allocation(dev, (unsigned)o->sn_group,
                                                   o->sequence_numbers))
            result = api_error("dlb_set_ldb_sequence_number_allocation");
    }
    for (i = 0; i < 2; ++i) {
        if (dlb_get_ldb_sequence_number_allocation(dev, i, &value) ||
            dlb_get_ldb_sequence_number_occupancy(dev, i, &used)) {
            result = api_error("read sequence-number group");
            break;
        }
        printf("group %u: sequence_numbers_per_queue=%u slots_in_use=%u\n", i, value, used);
    }
    if (dlb_close(dev)) result = api_error("dlb_close");
    return result;
}

int main(int argc, char **argv)
{
    struct options o;
    struct bench b;
    struct sigaction action = {0};
    struct win_obs *window = NULL;
    FILE *csv, *tcsv = NULL;
    unsigned t;
    int p = parse(argc, argv, &o), result = EXIT_SUCCESS;

    if (p > 0) return EXIT_SUCCESS;
    if (p < 0) { usage(stderr, argv[0]); return 2; }
    if (o.action == ACT_SHOW_SN || o.action == ACT_SET_SN)
        return sn_tool(&o) ? EXIT_FAILURE : EXIT_SUCCESS;
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) {
        perror("sigaction"); return EXIT_FAILURE;
    }
    if (o.cpu >= 0) {
        cpu_set_t allowed, chosen;
        if (sched_getaffinity(0, sizeof(allowed), &allowed)) {
            perror("sched_getaffinity"); return EXIT_FAILURE;
        }
        if (!CPU_ISSET(o.cpu, &allowed)) {
            fprintf(stderr, "CPU %d is outside this process's allowed affinity\n", o.cpu);
            return 2;
        }
        CPU_ZERO(&chosen);
        CPU_SET(o.cpu, &chosen);
        if (sched_setaffinity(0, sizeof(chosen), &chosen)) {
            perror("sched_setaffinity"); return EXIT_FAILURE;
        }
    }
    if (o.action == ACT_WINDOW) {
        window = calloc(o.total, sizeof(*window));
        if (!window) { perror("calloc"); return EXIT_FAILURE; }
    }
    csv = fopen(o.csv, "wx");
    if (!csv) { perror("create new CSV"); free(window); return EXIT_FAILURE; }
    if (o.action == ACT_WINDOW) {
        tcsv = fopen(o.trials_csv, "wx");
        if (!tcsv) { perror("create new trial CSV"); fclose(csv); free(window); return EXIT_FAILURE; }
    }
    if (o.action == ACT_GAPS) {
        if (fprintf(csv,
            "experiment,block,position,trial,mode,device,domain,sn_group,seq_numbers,"
            "credits,cq_depth,batch,first_gap,second_gap,window_us,event_id,worker_port,"
            "forward_rank,output_rank,phase_at_receive,gaps_open_at_receive,cpu_begin,"
            "cpu_end,send_begin_ns,send_end_ns,input_recv_ns,forward_begin_ns,"
            "forward_end_ns,output_recv_ns,send_retries,forward_retries,"
            "first_gap_forward_end_ns,second_gap_forward_end_ns,window1_ns,window2_ns,"
            "inflight_after_window1,inflight_after_window2,inflight_at_end,"
            "matches_input_order\n") < 0)
            result = EXIT_FAILURE;
    } else {
        if (fprintf(csv,
            "experiment,block,position,trial,mode,event0,total,event_id,worker_port,"
            "output_rank,send_begin_ns,send_end_ns,send_retries,worker_recv_ns,"
            "forward_begin_ns,forward_end_ns,forward_retries,output_recv_ns\n") < 0 ||
            fprintf(tcsv,
            "experiment,block,position,trial,mode,event0,device,domain,sn_group,"
            "seq_numbers,credits,cq_depth,history_per_port,total,stall_us,cpu_begin,"
            "cpu_end,plateau_ns,snapshot_ns,snap_sent,snap_worker_recv,snap_forwarded,"
            "snap_sink,snap_pending,snap_send_retries,snap_forward_retries,send_retries,"
            "forward_retries,in_queue_inflight,in_queue_waiting,out_queue_inflight,"
            "out_queue_waiting,hold_port_inflight,forward_port_inflight,"
            "release_begin_ns,release_end_ns,first_output_after_release_ns,done_ns,"
            "end_in_queue_inflight,end_in_queue_waiting,matches_input_order\n") < 0)
            result = EXIT_FAILURE;
    }
    if (result != EXIT_SUCCESS || fflush(csv) || (tcsv && fflush(tcsv))) {
        perror("write CSV header");
        result = EXIT_FAILURE;
    } else if (interrupted) {
        result = EXIT_FAILURE;
    } else {
        if (setup(&b, &o)) {
            result = EXIT_FAILURE;
        } else {
            for (t = 0; t < o.trials; ++t) {
                int failed = o.action == ACT_GAPS ? gap_trial(&b, &o, t, csv) :
                                                    win_trial(&b, &o, t, window, csv, tcsv);
                if (failed) { result = EXIT_FAILURE; break; }
            }
            if (result == EXIT_SUCCESS)
                fprintf(stderr, "%s: %u complete trials; payloads validated%s\n",
                        o.ordered ? "ordered" : "unordered", o.trials,
                        o.ordered ? "; restored order validated" :
                                    "; no order guarantee asserted");
        }
        if (cleanup(&b)) result = EXIT_FAILURE;
    }
    if (fclose(csv)) { perror("close CSV"); result = EXIT_FAILURE; }
    if (tcsv && fclose(tcsv)) { perror("close trial CSV"); result = EXIT_FAILURE; }
    free(window);
    if (result != EXIT_SUCCESS)
        fprintf(stderr, "Run incomplete; retain CSV with this failure log, not as a successful run.\n");
    return result;
}
