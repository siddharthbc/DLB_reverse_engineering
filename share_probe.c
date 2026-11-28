/*
 * share_probe.c - two-process sharing probe for Intel DLB (experiment 5).
 *
 * One program, two roles, run as separate processes on one authorized host:
 *
 *   --role driver    Creates its own scheduling domain with an ordered queue,
 *                    parks a known number of events behind a held event 0, and
 *                    holds that state while an observer probes. Writes an info
 *                    file with its assigned hardware IDs, then releases and
 *                    drains. This is the "victim" with known ground truth.
 *
 *   --role observer  Creates its OWN separate domain (a positive control), then
 *                    reads device counters through dlb_get_xstats across the
 *                    whole queue/port ID space - including IDs it does not own -
 *                    and optionally polls one queue over time. This tests
 *                    whether the scheduling domain isolates counter reads.
 *
 * Experiment 5a only. Each process uses only its own synthetic events and its
 * own scheduling domain. Nothing here changes a device-wide setting. The
 * observer only READS counters; it never sends work to another domain's queue.
 *
 * This is a separate program so that order_bench.c and reorder_bench.c, and
 * their recorded checksums, stay unchanged.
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
#error "share_probe requires Linux and a matching Intel libdlb SDK"
#endif

#define TAG 0xd1b0U
#define HOLDER 0U
#define FORWARDER 1U
#define WORKERS 2U
#define PORTS (WORKERS + 2U)
#define MAX_PARKED 64U          /* keep the parked count within the 64 limit */

#define STAT_QUEUE_INFLIGHT_COUNT 0x10000U
#define STAT_QUEUE_INFLIGHT_LIMIT 0x10001U
#define STAT_QUEUE_WAITING_COUNT 0x10006U
#define STAT_PORT_INFLIGHT_COUNT 0x20003U

enum role { ROLE_NONE, ROLE_DRIVER, ROLE_OBSERVER, ROLE_LOAD, ROLE_LATENCY };
enum loadkind { LOAD_NONE, LOAD_DLB, LOAD_CPU };

struct options {
    enum role role;
    int device, cpu, target_qid, load;
    unsigned parked, dwell_ms, duration_ms, sample_us, timeout_ms, plateau_ms, events;
    unsigned max_qid, max_port;
    const char *info, *stop, *sweep_csv, *poll_csv, *schedule, *truth_csv, *lat_csv;
};

struct bench {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t tx, sink, worker[WORKERS];
    int domain_id, in_queue, out_queue, tx_id, sink_id, worker_id[WORKERS];
    int sn_group;
    unsigned credits, cq_depth, history, sequence_numbers;
    bool combined;
    unsigned worker_owed[WORKERS], sink_owed;
    atomic_int alert;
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

static void sleep_us(unsigned us)
{
    struct timespec ts = {.tv_sec = us / 1000000U,
                          .tv_nsec = (long)(us % 1000000U) * 1000L};
    nanosleep(&ts, NULL);
}

static int api_error(const char *operation)
{
    fprintf(stderr, "%s: %s\n", operation, strerror(errno));
    return -1;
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
        fprintf(stderr, "Deadline exceeded during %s\n", operation);
        return -1;
    }
    return 0;
}

/* Read one device counter; returns -1 and sets *err on failure, else the value. */
static int64_t read_stat(dlb_hdl_t dev, uint32_t selector, uint32_t id, int *err)
{
    uint64_t value = 0;
    errno = 0;
    if (dlb_get_xstats(dev, selector, id, &value)) {
        if (err) *err = errno;
        return -1;
    }
    if (err) *err = 0;
    return (int64_t)value;
}

static void input_event(struct bench *b, dlb_event_t *e, uint64_t id)
{
    memset(e, 0, sizeof(*e));
    e->send.udata64 = id;
    e->send.udata16 = TAG;
    e->send.queue_id = (uint8_t)b->in_queue;
    e->send.sched_type = SCHED_ORDERED;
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
           e->recv.queue_id == b->in_queue && e->recv.sched_type == SCHED_ORDERED;
}

static int send_one(struct bench *b, dlb_port_hdl_t port, dlb_event_t *event,
                    bool forward, uint64_t deadline)
{
    unsigned spins = 0;
    for (;;) {
        int n;
        if (active(b, deadline, forward ? "forward" : "send")) return -1;
        n = forward ? dlb_forward(port, 1, event) : dlb_send(port, 1, event);
        if (n < 0) return api_error(forward ? "dlb_forward" : "dlb_send");
        if (n == 1) return 0;
        if (n != 0) { fprintf(stderr, "Unexpected enqueue count %d\n", n); return -1; }
        if ((++spins & 255U) == 0) sched_yield();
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

static int drain_sink_once(struct bench *b)
{
    dlb_event_t e;
    int n = dlb_recv(b->sink, 1, false, &e);
    if (n < 0) return api_error("dlb_recv sink");
    if (n == 1) {
        ++b->sink_owed;
        if (dlb_release(b->sink, 1) != 1) return api_error("dlb_release sink");
        --b->sink_owed;
        return 1;
    }
    if (n != 0) { fprintf(stderr, "Unexpected sink receive count %d\n", n); return -1; }
    return 0;
}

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
    b->domain_id = b->in_queue = b->out_queue = b->tx_id = b->sink_id = -1;
    b->sn_group = -1;
    for (i = 0; i < WORKERS; ++i) b->worker_id[i] = -1;
    b->cq_depth = 8;
    b->history = 16;
    b->credits = o->role == ROLE_DRIVER ? o->parked + 128U : 256U;
    if (b->credits < 256U) b->credits = 256U;
    if (b->credits > 8192U) b->credits = 8192U;

    if (dlb_open(o->device, &b->dev)) return api_error("dlb_open");
    if (dlb_get_dev_capabilities(b->dev, &cap)) return api_error("dlb_get_dev_capabilities");
    if (dlb_get_num_resources(b->dev, &r)) return api_error("dlb_get_num_resources");
    b->combined = cap.combined_credits;
    if (!r.num_sched_domains || r.num_ldb_queues < 2 || r.num_ldb_ports < PORTS ||
        r.max_contiguous_ldb_event_state_entries < PORTS * b->history) {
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
            r.max_contiguous_ldb_credits < b->credits || r.max_contiguous_dir_credits < 64) {
            fprintf(stderr, "Insufficient credit pools/credits\n"); return -1;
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
        if (alloc[i] >= 32 && alloc[i] <= 1024 && power_of_two(alloc[i])) { group = (int)i; break; }
    }
    if (group < 0) { fprintf(stderr, "No usable sequence-number group has a free slot\n"); return -1; }
    d.num_sn_slots[group] = 1;
    b->sn_group = group;
    b->sequence_numbers = alloc[group];
    d.num_ldb_queues = 2;
    d.num_ldb_ports = PORTS;
    d.num_ldb_event_state_entries = PORTS * b->history;

    b->domain_id = dlb_create_sched_domain(b->dev, &d);
    if (b->domain_id < 0) return api_error("dlb_create_sched_domain");
    b->domain = dlb_attach_sched_domain(b->dev, b->domain_id);
    if (!b->domain) return api_error("dlb_attach_sched_domain");
    pool = b->combined ? dlb_create_credit_pool(b->domain, (int)b->credits)
                       : dlb_create_ldb_credit_pool(b->domain, (int)b->credits);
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

    p.cq_depth = (uint16_t)b->cq_depth;
    p.num_ldb_event_state_entries = b->history;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    if (b->combined) p.credit_pool_id = (uint32_t)pool;
    else { p.ldb_credit_pool_id = (uint32_t)pool; p.dir_credit_pool_id = (uint32_t)dir_pool; }

    b->tx_id = dlb_create_ldb_port(b->domain, &p);
    if (b->tx_id < 0) return api_error("create producer port");
    b->tx = dlb_attach_ldb_port(b->domain, b->tx_id);
    if (!b->tx) return api_error("attach producer port");
    b->sink_id = dlb_create_ldb_port(b->domain, &p);
    if (b->sink_id < 0) return api_error("create consumer port");
    b->sink = dlb_attach_ldb_port(b->domain, b->sink_id);
    if (!b->sink) return api_error("attach consumer port");
    if (dlb_link_queue(b->sink, b->out_queue, 0)) return api_error("link output queue");
    for (i = 0; i < WORKERS; ++i) {
        b->worker_id[i] = dlb_create_ldb_port(b->domain, &p);
        if (b->worker_id[i] < 0) return api_error("create worker port");
        b->worker[i] = dlb_attach_ldb_port(b->domain, b->worker_id[i]);
        if (!b->worker[i]) return api_error("attach worker port");
        if (dlb_link_queue(b->worker[i], b->in_queue, 0)) return api_error("link input queue");
    }
    if (dlb_launch_domain_alert_thread(b->domain, on_alert, b))
        return api_error("dlb_launch_domain_alert_thread");
    if (dlb_start_sched_domain(b->domain)) return api_error("dlb_start_sched_domain");
    for (i = 0; i < WORKERS; ++i)
        if (dlb_disable_port_sched(b->worker[i])) return api_error("disable worker scheduling");

    fprintf(stderr,
        "role=%s device=/dev/dlb%d domain=%d in_queue=%d out_queue=%d tx=%d sink=%d "
        "worker0=%d worker1=%d sn_group=%d seq_numbers=%u credits=%u combined=%u\n",
        o->role == ROLE_DRIVER ? "driver" : o->role == ROLE_OBSERVER ? "observer" :
        o->role == ROLE_LOAD ? "load" : "latency", o->device, b->domain_id,
        b->in_queue, b->out_queue, b->tx_id, b->sink_id, b->worker_id[0], b->worker_id[1],
        b->sn_group, b->sequence_numbers, b->credits, (unsigned)b->combined);
    return 0;
}

static int cleanup(struct bench *b)
{
    unsigned i;
    int failed = 0;
    for (i = 0; i < WORKERS; ++i) {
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
    if (b->tx) { if (dlb_detach_port(b->tx)) failed = api_error("detach producer"); b->tx = NULL; }
    if (b->domain) {
        if (dlb_detach_sched_domain(b->domain)) failed = api_error("detach domain");
        b->domain = NULL;
    }
    if (b->domain_id >= 0 && b->dev) {
        if (dlb_reset_sched_domain(b->dev, b->domain_id)) failed = api_error("reset own domain");
        b->domain_id = -1;
    }
    if (b->dev) { if (dlb_close(b->dev)) failed = api_error("dlb_close"); b->dev = NULL; }
    return failed;
}

/* Park `parked` events behind a held event 0 in the ordered input queue. */
static int park(struct bench *b, unsigned parked, uint64_t deadline)
{
    dlb_event_t e;
    unsigned next_send = 1, forwarded = 0;

    if (dlb_enable_port_sched(b->worker[HOLDER])) return api_error("enable holder");
    input_event(b, &e, 0);
    if (send_one(b, b->tx, &e, false, deadline)) return -1;
    if (recv_one(b, b->worker[HOLDER], &e, deadline, &b->worker_owed[HOLDER])) return -1;
    if (!input_matches(b, &e, 0)) { fprintf(stderr, "holder event mismatch\n"); return -1; }
    if (dlb_disable_port_sched(b->worker[HOLDER])) return api_error("disable holder");
    if (parked == 1) return 0;
    if (dlb_enable_port_sched(b->worker[FORWARDER])) return api_error("enable forwarder");

    while (forwarded + 1 < parked) {
        int n;
        if (active(b, deadline, "park")) return -1;
        if (next_send < parked) {
            input_event(b, &e, next_send);
            n = dlb_send(b->tx, 1, &e);
            if (n < 0) return api_error("dlb_send");
            if (n == 1) ++next_send;
        }
        n = dlb_recv(b->worker[FORWARDER], 1, false, &e);
        if (n < 0) return api_error("dlb_recv forwarder");
        if (n == 1) {
            uint64_t id = e.recv.udata64;
            ++b->worker_owed[FORWARDER];
            if (!input_matches(b, &e, id) || id < 1 || id >= parked) {
                fprintf(stderr, "forwarded event mismatch (id %" PRIu64 ")\n", id);
                return -1;
            }
            output_event(b, &e, id);
            if (send_one(b, b->worker[FORWARDER], &e, true, deadline)) return -1;
            --b->worker_owed[FORWARDER];
            ++forwarded;
        }
        if (drain_sink_once(b) < 0) return -1;
    }
    return 0;
}

/* Forward the held event 0 and drain until the input queue empties and stays quiet. */
static int release_drain(struct bench *b, uint64_t deadline)
{
    dlb_event_t e;
    uint64_t quiet_until = 0;
    int err = 0;
    output_event(b, &e, 0);
    if (send_one(b, b->worker[HOLDER], &e, true, deadline)) return -1;
    --b->worker_owed[HOLDER];
    for (;;) {
        int n;
        int64_t inflight;
        if (active(b, deadline, "drain after release")) return -1;
        n = drain_sink_once(b);
        if (n < 0) return -1;
        if (n) { quiet_until = 0; continue; }
        inflight = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)b->in_queue, &err);
        if (inflight == 0) {
            if (!quiet_until) quiet_until = now_ns() + UINT64_C(2000000);
            else if (now_ns() >= quiet_until) break;
        } else {
            quiet_until = 0;
        }
        sleep_us(50);
    }
    return 0;
}

static int write_info(struct bench *b, const struct options *o, unsigned parked,
                      int64_t inflight, int64_t limit)
{
    FILE *info = fopen(o->info, "w");
    if (!info) return api_error("open info file");
    fprintf(info, "pid=%ld\ndevice=%d\ndomain_id=%d\nin_queue=%d\nout_queue=%d\n"
            "tx_port=%d\nsink_port=%d\nworker0_port=%d\nworker1_port=%d\n"
            "parked=%u\ninflight=%" PRId64 "\nlimit=%" PRId64 "\n",
            (long)getpid(), o->device, b->domain_id, b->in_queue, b->out_queue,
            b->tx_id, b->sink_id, b->worker_id[0], b->worker_id[1], parked,
            inflight, limit);
    if (fclose(info)) return api_error("close info file");
    return 0;
}

static unsigned parse_schedule(const char *text, unsigned *levels, unsigned max)
{
    unsigned count = 0;
    const char *s = text;
    while (*s && count < max) {
        char *end;
        unsigned long v;
        errno = 0;
        v = strtoul(s, &end, 10);
        if (end == s || errno || v < 1 || v > MAX_PARKED) return 0;
        levels[count++] = (unsigned)v;
        s = end;
        while (*s == ',' || *s == ' ') ++s;
    }
    return (*s == '\0') ? count : 0;
}

static int run_driver_single(struct bench *b, const struct options *o)
{
    uint64_t deadline = now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000);
    uint64_t dwell_end;
    int64_t inflight, limit, waiting;
    int err = 0;

    if (park(b, o->parked, deadline)) return -1;
    inflight = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)b->in_queue, &err);
    limit = read_stat(b->dev, STAT_QUEUE_INFLIGHT_LIMIT, (uint32_t)b->in_queue, &err);
    waiting = read_stat(b->dev, STAT_QUEUE_WAITING_COUNT, (uint32_t)b->in_queue, &err);
    fprintf(stderr, "parked %u; own queue inflight=%" PRId64 " limit=%" PRId64
            " waiting=%" PRId64 "\n", o->parked, inflight, limit, waiting);
    if (inflight != (int64_t)o->parked)
        fprintf(stderr, "WARNING: inflight %" PRId64 " != parked %u\n", inflight, o->parked);
    if (write_info(b, o, o->parked, inflight, limit)) return -1;

    dwell_end = now_ns() + (uint64_t)o->dwell_ms * UINT64_C(1000000);
    while (now_ns() < dwell_end) {
        if (interrupted || atomic_load(&b->alert)) break;
        if (o->stop && access(o->stop, F_OK) == 0) break;
        if (drain_sink_once(b) < 0) return -1;
        sleep_us(1000);
    }
    if (atomic_load(&b->alert)) { fprintf(stderr, "alert during dwell\n"); return -1; }
    if (release_drain(b, now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000))) return -1;
    fprintf(stderr, "released and drained; input queue empty\n");
    return 0;
}

/* Cycle the ordered queue through a known occupancy schedule so the observer can
 * be checked against ground truth. Each level is parked, held for plateau_ms,
 * then released and drained before the next. */
static int run_driver_waveform(struct bench *b, const struct options *o)
{
    unsigned levels[256], count, k;
    FILE *truth = NULL;
    int err = 0;

    count = parse_schedule(o->schedule, levels, 256U);
    if (!count) { fprintf(stderr, "bad --schedule\n"); return -1; }
    if (o->truth_csv) {
        truth = fopen(o->truth_csv, "wx");
        if (!truth) return api_error("create truth CSV");
        if (fprintf(truth, "abs_ns,phase,level,inflight\n") < 0) return api_error("write truth header");
    }
    if (write_info(b, o, levels[0], 0, 64)) { if (truth) fclose(truth); return -1; }
    fprintf(stderr, "waveform of %u plateaus, %u ms each, on in_queue=%d\n",
            count, o->plateau_ms, b->in_queue);

    for (k = 0; k < count; ++k) {
        uint64_t plateau_end;
        int64_t inflight;
        if (interrupted || atomic_load(&b->alert)) break;
        if (o->stop && access(o->stop, F_OK) == 0) break;
        if (park(b, levels[k], now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000)))
            { if (truth) fclose(truth); return -1; }
        inflight = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)b->in_queue, &err);
        if (truth && fprintf(truth, "%" PRIu64 ",plateau,%u,%" PRId64 "\n",
                    now_ns(), levels[k], inflight) < 0) { fclose(truth); return -1; }
        plateau_end = now_ns() + (uint64_t)o->plateau_ms * UINT64_C(1000000);
        while (now_ns() < plateau_end) {
            if (interrupted || atomic_load(&b->alert)) break;
            if (drain_sink_once(b) < 0) { if (truth) fclose(truth); return -1; }
            sleep_us(500);
        }
        if (release_drain(b, now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000)))
            { if (truth) fclose(truth); return -1; }
        if (truth && fprintf(truth, "%" PRIu64 ",drain,0,0\n", now_ns()) < 0)
            { fclose(truth); return -1; }
        if (truth && fflush(truth)) { fclose(truth); return api_error("flush truth"); }
    }
    if (truth && fclose(truth)) return api_error("close truth CSV");
    fprintf(stderr, "waveform complete\n");
    return 0;
}

static int run_driver(struct bench *b, const struct options *o)
{
    return o->schedule ? run_driver_waveform(b, o) : run_driver_single(b, o);
}

static int run_observer(struct bench *b, const struct options *o)
{
    FILE *poll;
    uint32_t id;
    uint64_t t0, burst0, end, next;
    int err = 0;

    if (o->sweep_csv) {
        FILE *sweep = fopen(o->sweep_csv, "wx");
        unsigned readable = 0, foreign_readable = 0;
        if (!sweep) return api_error("create sweep CSV");
        if (fprintf(sweep, "scope,id,is_own,errno,limit,count,waiting\n") < 0)
            return api_error("write sweep header");
        for (id = 0; id < o->max_qid; ++id) {
            int e_lim = 0, e_cnt = 0, e_wait = 0;
            int64_t lim = read_stat(b->dev, STAT_QUEUE_INFLIGHT_LIMIT, id, &e_lim);
            int64_t cnt = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, id, &e_cnt);
            int64_t wait = read_stat(b->dev, STAT_QUEUE_WAITING_COUNT, id, &e_wait);
            int own = ((int)id == b->in_queue || (int)id == b->out_queue);
            if (e_lim == 0) { ++readable; if (!own) ++foreign_readable; }
            if (fprintf(sweep, "queue,%u,%d,%d,%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                        id, own, e_lim, lim, cnt, wait) < 0)
                return api_error("write sweep row");
        }
        for (id = 0; id < o->max_port; ++id) {
            int e_cnt = 0;
            int64_t cnt = read_stat(b->dev, STAT_PORT_INFLIGHT_COUNT, id, &e_cnt);
            int own = ((int)id == b->tx_id || (int)id == b->sink_id ||
                       (int)id == b->worker_id[0] || (int)id == b->worker_id[1]);
            if (fprintf(sweep, "port,%u,%d,%d,-1,%" PRId64 ",-1\n", id, own, e_cnt, cnt) < 0)
                return api_error("write sweep row");
        }
        if (fclose(sweep)) return api_error("close sweep CSV");
        fprintf(stderr, "sweep: %u of %u queue IDs readable, %u of them not owned by this process\n",
                readable, o->max_qid, foreign_readable);
    }

    if (o->target_qid < 0) {
        fprintf(stderr, "no target queue supplied; sweep only\n");
        return 0;
    }
    /* Raw read latency over a short burst, to report the channel's sample rate. */
    burst0 = now_ns();
    for (id = 0; id < 1000U; ++id)
        (void)read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)o->target_qid, &err);
    fprintf(stderr, "raw read latency about %.3f us/read over 1000 reads\n",
            (double)(now_ns() - burst0) / 1000.0 / 1000.0);

    poll = fopen(o->poll_csv, "wx");
    if (!poll) return api_error("create poll CSV");
    if (fprintf(poll, "abs_ns,qid,errno,count,limit\n") < 0)
        return api_error("write poll header");
    t0 = now_ns();
    end = t0 + (uint64_t)o->duration_ms * UINT64_C(1000000);
    next = t0;
    while (now_ns() < end) {
        int e_cnt = 0, e_lim = 0;
        int64_t cnt, lim;
        uint64_t ts, nowns;
        if (interrupted) break;
        ts = now_ns();
        cnt = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)o->target_qid, &e_cnt);
        lim = read_stat(b->dev, STAT_QUEUE_INFLIGHT_LIMIT, (uint32_t)o->target_qid, &e_lim);
        if (fprintf(poll, "%" PRIu64 ",%d,%d,%" PRId64 ",%" PRId64 "\n",
                    ts, o->target_qid, e_cnt, cnt, lim) < 0)
            return api_error("write poll row");
        next += (uint64_t)o->sample_us * UINT64_C(1000);
        nowns = now_ns();
        if (next > nowns) sleep_us((unsigned)((next - nowns) / UINT64_C(1000)));
    }
    if (fclose(poll)) return api_error("close poll CSV");
    {
        int e = 0;
        int64_t cnt = read_stat(b->dev, STAT_QUEUE_INFLIGHT_COUNT, (uint32_t)o->target_qid, &e);
        int64_t lim = read_stat(b->dev, STAT_QUEUE_INFLIGHT_LIMIT, (uint32_t)o->target_qid, &e);
        fprintf(stderr, "target queue %d: last read count=%" PRId64 " limit=%" PRId64
                " (errno %d)\n", o->target_qid, cnt, lim, e);
    }
    return 0;
}

/* ------------------------------------------- experiment 5b: timing contention */

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static uint32_t pct(const uint32_t *sorted, unsigned n, double p)
{
    unsigned k;
    if (!n) return 0;
    k = (unsigned)(p * (n - 1) + 0.5);
    return sorted[k];
}

/* Victim: single-event round-trip latency (send -> worker -> forward -> consumer),
 * one event in flight at a time, over `events` iterations. */
static int run_latency(struct bench *b, const struct options *o)
{
    dlb_event_t e;
    uint32_t *lat, *sorted;
    unsigned i, n = o->events;
    uint64_t sum = 0;

    lat = malloc((size_t)n * sizeof(*lat));
    if (!lat) { perror("malloc"); return -1; }
    if (dlb_enable_port_sched(b->worker[0])) { free(lat); return api_error("enable worker"); }
    for (i = 0; i < n; ++i) {
        uint64_t deadline = now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000);
        uint64_t t0;
        if (active(b, deadline, "latency")) { free(lat); return -1; }
        input_event(b, &e, i);
        t0 = now_ns();
        if (send_one(b, b->tx, &e, false, deadline)) { free(lat); return -1; }
        if (recv_one(b, b->worker[0], &e, deadline, &b->worker_owed[0])) { free(lat); return -1; }
        if (!input_matches(b, &e, i)) { fprintf(stderr, "latency event mismatch\n"); free(lat); return -1; }
        output_event(b, &e, i);
        if (send_one(b, b->worker[0], &e, true, deadline)) { free(lat); return -1; }
        --b->worker_owed[0];
        if (recv_one(b, b->sink, &e, deadline, &b->sink_owed)) { free(lat); return -1; }
        if (dlb_release(b->sink, 1) != 1) { free(lat); return api_error("release sink"); }
        --b->sink_owed;
        lat[i] = (uint32_t)(now_ns() - t0);
        sum += lat[i];
    }
    if (dlb_disable_port_sched(b->worker[0])) { free(lat); return api_error("disable worker"); }
    if (o->lat_csv) {
        FILE *csv = fopen(o->lat_csv, "wx");
        if (!csv) { free(lat); return api_error("create latency CSV"); }
        if (fprintf(csv, "ns\n") < 0) { fclose(csv); free(lat); return api_error("write latency CSV"); }
        for (i = 0; i < n; ++i)
            if (fprintf(csv, "%u\n", lat[i]) < 0) { fclose(csv); free(lat); return api_error("write latency CSV"); }
        if (fclose(csv)) { free(lat); return api_error("close latency CSV"); }
    }
    sorted = malloc((size_t)n * sizeof(*sorted));
    if (!sorted) { free(lat); perror("malloc"); return -1; }
    memcpy(sorted, lat, (size_t)n * sizeof(*sorted));
    qsort(sorted, n, sizeof(*sorted), cmp_u32);
    fprintf(stderr, "latency over %u events (ns): mean=%.0f p50=%u p90=%u p99=%u max=%u\n",
            n, (double)sum / n, pct(sorted, n, 0.5), pct(sorted, n, 0.9),
            pct(sorted, n, 0.99), sorted[n - 1]);
    free(sorted);
    free(lat);
    return 0;
}

/* Attacker: generate load in a SEPARATE domain for `duration_ms`. LOAD_DLB floods
 * its own pipeline; LOAD_CPU spins without touching the device (attribution
 * control: same core occupancy, no DLB traffic). */
static int run_load(struct bench *b, const struct options *o)
{
    uint64_t end = now_ns() + (uint64_t)o->duration_ms * UINT64_C(1000000);
    dlb_event_t e;
    unsigned window = 64, inflight = 0;
    uint64_t id = 0, done = 0;

    if (o->load == LOAD_CPU) {
        volatile uint64_t acc = 0;
        uint64_t k = 0;
        fprintf(stderr, "cpu load for %u ms\n", o->duration_ms);
        while (now_ns() < end) {
            unsigned j;
            for (j = 0; j < 200000U; ++j) acc += (k++) * UINT64_C(2654435761);
            if (interrupted) break;
        }
        (void)acc;
        fprintf(stderr, "cpu load done\n");
        return 0;
    }
    if (dlb_enable_port_sched(b->worker[0])) return api_error("enable worker");
    fprintf(stderr, "dlb load for %u ms\n", o->duration_ms);
    while (now_ns() < end) {
        int n;
        if (interrupted || atomic_load(&b->alert)) break;
        while (inflight < window) {
            input_event(b, &e, id);
            n = dlb_send(b->tx, 1, &e);
            if (n < 0) return api_error("dlb_send");
            if (n != 1) break;
            ++id; ++inflight;
        }
        n = dlb_recv(b->worker[0], 1, false, &e);
        if (n < 0) return api_error("dlb_recv worker");
        if (n == 1) {
            uint64_t deadline = now_ns() + (uint64_t)o->timeout_ms * UINT64_C(1000000);
            ++b->worker_owed[0];
            output_event(b, &e, e.recv.udata64);
            if (send_one(b, b->worker[0], &e, true, deadline)) return -1;
            --b->worker_owed[0];
        }
        n = dlb_recv(b->sink, 1, false, &e);
        if (n < 0) return api_error("dlb_recv sink");
        if (n == 1) {
            ++b->sink_owed;
            if (dlb_release(b->sink, 1) != 1) return api_error("release sink");
            --b->sink_owed;
            --inflight;
            ++done;
        }
    }
    if (dlb_disable_port_sched(b->worker[0])) return api_error("disable worker");
    fprintf(stderr, "dlb load done: %" PRIu64 " events forwarded through\n", done);
    return 0;
}

static void usage(FILE *out, const char *program)
{
    fprintf(out,
        "Usage: %s --role {driver|observer|load|latency} --device N [options]\n"
        "Shared options:\n"
        "  --device N          Explicit /dev/dlbN\n"
        "  --cpu N             Pin this process to an allowed CPU\n"
        "  --timeout-ms N      Deadline for the park and drain phases [10000]\n"
        "Driver (the victim with known ground truth):\n"
        "  --parked N          Events parked behind held event 0, 1..%u [40]\n"
        "  --dwell-ms N        How long to hold the parked state [15000]\n"
        "  --info FILE         Write assigned hardware IDs here (required)\n"
        "  --stop FILE         Stop early when this file appears (optional)\n"
        "  --schedule L,L,...  Cycle these occupancy levels instead of one (waveform)\n"
        "  --plateau-ms N      Hold each scheduled level this long [300]\n"
        "  --truth-csv FILE    Ground-truth log for the waveform (optional, with --schedule)\n"
        "Observer (reads counters only; never sends to another domain):\n"
        "  --sweep-csv FILE    Per-ID counter sweep (optional; refuses to overwrite)\n"
        "  --poll-csv FILE     Timestamped samples of --target-qid (needs --target-qid)\n"
        "  --target-qid N      Queue ID to poll over time [none]\n"
        "  --duration-ms N     Poll duration [2000]\n"
        "  --sample-us N       Interval between samples [1000]\n"
        "  --max-qid N         Sweep queue IDs 0..N-1 [34]\n"
        "  --max-port N        Sweep port IDs 0..N-1 [66]\n"
        "Load generator (5b attacker; its own separate domain):\n"
        "  --load dlb|cpu      dlb floods its own pipeline; cpu spins without the device\n"
        "  --duration-ms N     How long to generate load [2000]\n"
        "Latency victim (5b; its own separate domain):\n"
        "  --events N          Round-trip latency samples, 1..100000000 [50000]\n"
        "  --lat-csv FILE      Per-event latency log (optional)\n"
        "  --help              Print this help without opening hardware\n"
        "Each process uses only its own synthetic events and its own scheduling\n"
        "domain. The observer only reads counters. No device-wide setting changes.\n",
        program, MAX_PARKED);
}

static int parse(int argc, char **argv, struct options *o)
{
    static const struct option opts[] = {
        {"role", required_argument, NULL, 'R'},
        {"device", required_argument, NULL, 'd'},
        {"cpu", required_argument, NULL, 'c'},
        {"timeout-ms", required_argument, NULL, 't'},
        {"parked", required_argument, NULL, 'k'},
        {"dwell-ms", required_argument, NULL, 'w'},
        {"info", required_argument, NULL, 'i'},
        {"stop", required_argument, NULL, 'x'},
        {"sweep-csv", required_argument, NULL, 's'},
        {"poll-csv", required_argument, NULL, 'o'},
        {"target-qid", required_argument, NULL, 'T'},
        {"duration-ms", required_argument, NULL, 'D'},
        {"sample-us", required_argument, NULL, 'u'},
        {"max-qid", required_argument, NULL, 'Q'},
        {"max-port", required_argument, NULL, 'P'},
        {"schedule", required_argument, NULL, 'S'},
        {"truth-csv", required_argument, NULL, 'y'},
        {"plateau-ms", required_argument, NULL, 'm'},
        {"load", required_argument, NULL, 'L'},
        {"events", required_argument, NULL, 'E'},
        {"lat-csv", required_argument, NULL, 'z'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c;
    unsigned n;
    *o = (struct options){.role = ROLE_NONE, .device = -1, .cpu = -1, .target_qid = -1,
                          .parked = 40, .dwell_ms = 15000, .duration_ms = 2000,
                          .sample_us = 1000, .timeout_ms = 10000, .max_qid = 34,
                          .max_port = 66, .plateau_ms = 300, .events = 50000};
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'R':
            if (!strcmp(optarg, "driver")) o->role = ROLE_DRIVER;
            else if (!strcmp(optarg, "observer")) o->role = ROLE_OBSERVER;
            else if (!strcmp(optarg, "load")) o->role = ROLE_LOAD;
            else if (!strcmp(optarg, "latency")) o->role = ROLE_LATENCY;
            else return -1;
            break;
        case 'd':
            if (numeric(optarg, INT_MAX, &n)) return -1;
            o->device = (int)n;
            break;
        case 'c':
            if (numeric(optarg, CPU_SETSIZE - 1, &n)) return -1;
            o->cpu = (int)n;
            break;
        case 't':
            if (numeric(optarg, 600000, &o->timeout_ms) || !o->timeout_ms) return -1;
            break;
        case 'k':
            if (numeric(optarg, MAX_PARKED, &o->parked) || !o->parked) return -1;
            break;
        case 'w':
            if (numeric(optarg, 600000, &o->dwell_ms)) return -1;
            break;
        case 'i': o->info = optarg; break;
        case 'x': o->stop = optarg; break;
        case 's': o->sweep_csv = optarg; break;
        case 'o': o->poll_csv = optarg; break;
        case 'T':
            if (numeric(optarg, 1023, &n)) return -1;
            o->target_qid = (int)n;
            break;
        case 'D':
            if (numeric(optarg, 600000, &o->duration_ms) || !o->duration_ms) return -1;
            break;
        case 'u':
            if (numeric(optarg, 1000000, &o->sample_us)) return -1;
            break;
        case 'Q':
            if (numeric(optarg, 1024, &o->max_qid) || !o->max_qid) return -1;
            break;
        case 'P':
            if (numeric(optarg, 1024, &o->max_port) || !o->max_port) return -1;
            break;
        case 'S': o->schedule = optarg; break;
        case 'y': o->truth_csv = optarg; break;
        case 'm':
            if (numeric(optarg, 600000, &o->plateau_ms) || !o->plateau_ms) return -1;
            break;
        case 'L':
            if (!strcmp(optarg, "dlb")) o->load = LOAD_DLB;
            else if (!strcmp(optarg, "cpu")) o->load = LOAD_CPU;
            else return -1;
            break;
        case 'E':
            if (numeric(optarg, 100000000, &o->events) || !o->events) return -1;
            break;
        case 'z': o->lat_csv = optarg; break;
        case 'h': usage(stdout, argv[0]); return 1;
        default: return -1;
        }
    }
    if (optind != argc || o->device < 0) return -1;
    if (o->role == ROLE_DRIVER)
        return (o->info && *o->info) ? 0 : -1;
    if (o->role == ROLE_OBSERVER) {
        bool has_sweep = o->sweep_csv && *o->sweep_csv;
        bool has_poll = o->poll_csv && *o->poll_csv;
        if (has_poll && o->target_qid < 0) return -1;   /* polling needs a target queue */
        return (has_sweep || has_poll) ? 0 : -1;
    }
    if (o->role == ROLE_LOAD)
        return (o->load != LOAD_NONE) ? 0 : -1;
    if (o->role == ROLE_LATENCY)
        return 0;
    return -1;
}

int main(int argc, char **argv)
{
    struct options o;
    struct bench b;
    struct sigaction action = {0};
    int p = parse(argc, argv, &o), result = EXIT_SUCCESS;

    if (p > 0) return EXIT_SUCCESS;
    if (p < 0) { usage(stderr, argv[0]); return 2; }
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
    if (build_domain(&b, &o)) {
        result = EXIT_FAILURE;
    } else {
        int failed;
        switch (o.role) {
        case ROLE_DRIVER: failed = run_driver(&b, &o); break;
        case ROLE_OBSERVER: failed = run_observer(&b, &o); break;
        case ROLE_LOAD: failed = run_load(&b, &o); break;
        case ROLE_LATENCY: failed = run_latency(&b, &o); break;
        default: failed = 1; break;
        }
        if (failed) result = EXIT_FAILURE;
    }
    if (cleanup(&b)) result = EXIT_FAILURE;
    if (result != EXIT_SUCCESS)
        fprintf(stderr, "Run incomplete.\n");
    return result;
}
