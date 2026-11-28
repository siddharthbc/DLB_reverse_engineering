/*
 * Single-process Intel libdlb ordering characterization, Linux / libdlb 8.9 API.
 *
 * Build against the course-installed matching Intel driver/library:
 *   cc -O2 -std=c11 -Wall -Wextra -Werror -I/path/to/libdlb order_bench.c \
 *      -L/path/to/libdlb -ldlb -pthread -o order_bench
 *
 * The program allocates only its own scheduling domain. It never binds a PCI
 * device, changes global sequence-number allocation, or accesses other domains.
 * All events contain synthetic integers, not pointers or application data.
 *
 * Intel sources used to check the API and the two-pass ordering semantics:
 * https://downloadmirror.intel.com/823245/DLB_SW_User_Guide.pdf
 * https://cdrdv2-public.intel.com/613545/613545-dlb2-0-programmerguide-rev0-9.pdf
 * Intel-copyright libdlb 8.9 headers/examples inspected in this public mirror:
 * https://github.com/ece-fast-lab/ISCA-2025-DLB/tree/main/src/dlb_8.9.0/libdlb
 * Use the official matching SDK to build; that research mirror is modified.
 *
 * One thread serially seeds one event into each worker port. Scheduling is
 * enabled on only that worker while seeding, then disabled again. Workers can
 * still enqueue with scheduling disabled. Each holds exactly one event, so
 * forwarding workers in either order respects the per-port oldest-event-first
 * release rule. An unordered output queue has one consumer. Ordered input
 * should restore the original order at that consumer; unordered input has no
 * order guarantee, so only payload integrity/completeness is asserted there.
 *
 * This is an ordering/correctness baseline, not a throughput or hidden pipeline
 * latency measurement. Timings include this serial host orchestration, polling,
 * clock calls, and deliberate holding time. Polling has a per-trial deadline;
 * kernel/driver API call duration is outside that user-space timeout mechanism.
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
#error "order_bench requires Linux and a matching Intel libdlb SDK"
#endif

#define MAX_BATCH 8U
#define CQ_DEPTH 8U
#define HISTORY_PER_PORT (2U * CQ_DEPTH)
#define TAG 0xd1b0U
#define DEFAULT_REVERSE_HOLD_US 20U

struct options {
    int device, cpu;
    unsigned batch, trials, timeout_ms, hold_us;
    bool submission_order;
    const char *mode, *csv;
};

struct bench {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t tx, sink, worker[MAX_BATCH];
    int domain_id, in_queue, out_queue, worker_id[MAX_BATCH];
    unsigned batch, credits, sequence_numbers;
    bool ordered, combined;
    unsigned worker_owed[MAX_BATCH], sink_owed;
    atomic_int alert;
};

struct observation {
    uint64_t send_begin, send_end, input_recv;
    uint64_t forward_begin, forward_end, output_recv;
    unsigned send_retries, forward_retries, forward_rank, output_rank, forwards_at_receive;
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

static void usage(FILE *out, const char *program)
{
    fprintf(out,
        "Usage: %s --device N --csv NEW.csv [options]\n"
        "  --device N         Explicit /dev/dlbN; no device auto-selection\n"
        "  --csv NEW.csv      New output file (refuses to overwrite)\n"
        "  --mode MODE        ordered, unordered, or both [both]\n"
        "  --batch N          Events/worker ports per trial, 2..8 [4]\n"
        "  --trials N         Trials per mode, 1..1000 [20]\n"
        "  --forward-order ORDER  reverse or submission [reverse]\n"
        "  --hold-us N        Microseconds to hold event 0 [20 for reverse; 0 for submission]\n"
        "                     Must be shorter than the trial deadline\n"
        "  --timeout-ms N     Polling deadline per trial, 1..10000 [1000]\n"
        "  --cpu N            Pin orchestration thread to an allowed CPU\n"
        "  --help             Print this help without opening hardware\n"
        "Uses only this process's synthetic events and allocated domain.\n"
        "Requires the preconfigured Intel DLB driver and matching libdlb 8.9 API.\n"
        "Output timestamps use CLOCK_MONOTONIC_RAW nanoseconds.\n",
        program);
}

static int parse(int argc, char **argv, struct options *o)
{
    static const struct option opts[] = {
        {"device", required_argument, NULL, 'd'},
        {"csv", required_argument, NULL, 'o'},
        {"mode", required_argument, NULL, 'm'},
        {"batch", required_argument, NULL, 'b'},
        {"trials", required_argument, NULL, 'n'},
        {"forward-order", required_argument, NULL, 'f'},
        {"hold-us", required_argument, NULL, 'u'},
        {"timeout-ms", required_argument, NULL, 't'},
        {"cpu", required_argument, NULL, 'c'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c;
    unsigned n;
    bool hold_specified = false;
    *o = (struct options){.device = -1, .cpu = -1, .batch = 4,
                          .trials = 20, .timeout_ms = 1000, .mode = "both"};
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'd':
            if (numeric(optarg, INT_MAX, &n)) return -1;
            o->device = (int)n;
            break;
        case 'o': o->csv = optarg; break;
        case 'm': o->mode = optarg; break;
        case 'b':
            if (numeric(optarg, MAX_BATCH, &o->batch) || o->batch < 2) return -1;
            break;
        case 'n':
            if (numeric(optarg, 1000, &o->trials) || !o->trials) return -1;
            break;
        case 'f':
            if (strcmp(optarg, "reverse") && strcmp(optarg, "submission")) return -1;
            o->submission_order = !strcmp(optarg, "submission");
            break;
        case 'u':
            if (numeric(optarg, UINT_MAX, &o->hold_us)) return -1;
            hold_specified = true;
            break;
        case 't':
            if (numeric(optarg, 10000, &o->timeout_ms) || !o->timeout_ms) return -1;
            break;
        case 'c':
            if (numeric(optarg, CPU_SETSIZE - 1, &n)) return -1;
            o->cpu = (int)n;
            break;
        case 'h': usage(stdout, argv[0]); return 1;
        default: return -1;
        }
    }
    if (optind != argc || o->device < 0 || !o->csv || !*o->csv)
        return -1;
    if (strcmp(o->mode, "ordered") && strcmp(o->mode, "unordered") &&
        strcmp(o->mode, "both"))
        return -1;
    if (!hold_specified && !o->submission_order)
        o->hold_us = DEFAULT_REVERSE_HOLD_US;
    if ((o->submission_order && o->hold_us) || o->hold_us >= o->timeout_ms * 1000U)
        return -1;
    return 0;
}

static int make_port(struct bench *b, int pool, int dir_pool,
                     dlb_port_hdl_t *handle, int *id)
{
    dlb_create_port_t p = {0};
    p.cq_depth = CQ_DEPTH;
    p.num_ldb_event_state_entries = HISTORY_PER_PORT;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    if (b->combined) {
        p.credit_pool_id = (uint32_t)pool;
    } else {
        p.ldb_credit_pool_id = (uint32_t)pool;
        p.dir_credit_pool_id = (uint32_t)dir_pool;
    }
    *id = dlb_create_ldb_port(b->domain, &p);
    if (*id < 0) return api_error("dlb_create_ldb_port");
#ifdef DLB_ISCA_2025_LIBRARY
    *handle = dlb_attach_ldb_port(b->domain, *id, NULL);
#else
    *handle = dlb_attach_ldb_port(b->domain, *id);
#endif
    return *handle ? 0 : api_error("dlb_attach_ldb_port");
}

static int setup(struct bench *b, const struct options *o, bool ordered)
{
    dlb_dev_cap_t cap = {0};
    dlb_resources_t r = {0};
    dlb_create_sched_domain_t d = {0};
    dlb_create_ldb_queue_t q = {0};
    unsigned i, ports = o->batch + 2, seq = 0;
    int group = -1, pool, dir_pool = -1, id;

    memset(b, 0, sizeof(*b));
    atomic_init(&b->alert, 0);
    b->domain_id = -1;
    b->batch = o->batch;
    b->ordered = ordered;
    /* Modest fixed allocation; not all resources reported by the device. */
    b->credits = 64U * ports;
    if (dlb_open(o->device, &b->dev)) return api_error("dlb_open");
    if (dlb_get_dev_capabilities(b->dev, &cap))
        return api_error("dlb_get_dev_capabilities");
    if (dlb_get_num_resources(b->dev, &r))
        return api_error("dlb_get_num_resources");
    b->combined = cap.combined_credits;
    if (!r.num_sched_domains || r.num_ldb_queues < 2 || r.num_ldb_ports < ports ||
        r.max_contiguous_ldb_event_state_entries < ports * HISTORY_PER_PORT) {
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
    if (ordered) {
        for (i = 0; i < 2; ++i) {
            if (!r.num_sn_slots[i]) continue;
            if (dlb_get_ldb_sequence_number_allocation(b->dev, i, &seq))
                return api_error("dlb_get_ldb_sequence_number_allocation");
            if (seq >= 32 && seq <= 1024 && (seq & (seq - 1)) == 0 &&
                seq >= b->batch) { group = (int)i; break; }
        }
        if (group < 0) {
            fprintf(stderr, "No existing sequence-number group has an available slot\n");
            return -1;
        }
        d.num_sn_slots[group] = 1;
        b->sequence_numbers = seq;
    }
    d.num_ldb_queues = 2;
    d.num_ldb_ports = ports;
    d.num_ldb_event_state_entries = ports * HISTORY_PER_PORT;
    b->domain_id = dlb_create_sched_domain(b->dev, &d);
    if (b->domain_id < 0) return api_error("dlb_create_sched_domain");
#ifdef DLB_ISCA_2025_LIBRARY
    b->domain = dlb_attach_sched_domain(b->dev, b->domain_id, NULL);
#else
    b->domain = dlb_attach_sched_domain(b->dev, b->domain_id);
#endif
    if (!b->domain) return api_error("dlb_attach_sched_domain");
    pool = b->combined ? dlb_create_credit_pool(b->domain, b->credits) :
                        dlb_create_ldb_credit_pool(b->domain, b->credits);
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
    if (make_port(b, pool, dir_pool, &b->tx, &id) ||
        make_port(b, pool, dir_pool, &b->sink, &id)) return -1;
    if (dlb_link_queue(b->sink, b->out_queue, 0))
        return api_error("link output queue");
    for (i = 0; i < b->batch; ++i) {
        if (make_port(b, pool, dir_pool, &b->worker[i], &b->worker_id[i])) return -1;
        if (dlb_link_queue(b->worker[i], b->in_queue, 0))
            return api_error("link input queue");
    }
    if (dlb_launch_domain_alert_thread(b->domain, on_alert, b))
        return api_error("dlb_launch_domain_alert_thread");
    if (dlb_start_sched_domain(b->domain))
        return api_error("dlb_start_sched_domain");
    for (i = 0; i < b->batch; ++i) {
        if (dlb_disable_port_sched(b->worker[i]))
            return api_error("disable worker scheduling");
    }
    fprintf(stderr,
        "mode=%s device=/dev/dlb%d domain=%d batch=%u ports=%u cq_depth=%u "
        "history_per_port=%u ldb_or_combined_credits=%u combined=%u seq_numbers=%u "
        "forward_order=%s hold_us=%u\n",
        ordered ? "ordered" : "unordered", o->device, b->domain_id, b->batch,
        ports, CQ_DEPTH, HISTORY_PER_PORT, b->credits, (unsigned)b->combined,
        b->sequence_numbers, o->submission_order ? "submission" : "reverse", o->hold_us);
    return 0;
}

static int cleanup(struct bench *b)
{
    unsigned i;
    int failed = 0;
    /* Release only events this process actually received and still owes. */
    for (i = 0; i < b->batch; ++i) {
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

static int record_output(struct bench *b, dlb_event_t *e,
                         struct observation *v, uint64_t base,
                         unsigned rank, unsigned forwards)
{
    uint64_t id = e->recv.udata64;
    unsigned i;
    if (e->recv.error || id < base || id >= base + b->batch ||
        e->recv.udata16 != TAG || e->recv.queue_id != b->out_queue ||
        e->recv.sched_type != SCHED_UNORDERED) {
        fprintf(stderr, "Output event payload/queue/scheduling mismatch\n");
        return -1;
    }
    i = (unsigned)(id - base);
    if (v[i].output_recv || !v[i].forward_end) {
        fprintf(stderr, "Duplicate output event or event received before forwarding\n");
        return -1;
    }
    v[i].output_rank = rank;
    v[i].output_recv = now_ns();
    v[i].forwards_at_receive = forwards;
    if (dlb_release(b->sink, 1) != 1) return api_error("dlb_release sink");
    --b->sink_owed;
    return 0;
}

static int trial(struct bench *b, const struct options *o, unsigned t, FILE *csv)
{
    struct observation v[MAX_BATCH] = {0};
    dlb_event_t e;
    uint64_t origin = now_ns(), base = (uint64_t)t * MAX_BATCH;
    uint64_t deadline = origin + (uint64_t)o->timeout_ms * UINT64_C(1000000);
    uint64_t measured_hold_ns;
    unsigned i, forward_rank, rank = 0;
    int cpu_begin = sched_getcpu(), cpu_end;
    bool matches = true;

    if (empty_sink(b)) return -1;
    for (i = 0; i < b->batch; ++i) {
        if (active(b, deadline, "seed worker")) return -1;
        if (dlb_enable_port_sched(b->worker[i]))
            return api_error("enable worker scheduling");
        memset(&e, 0, sizeof(e));
        e.send.udata64 = base + i;
        e.send.udata16 = TAG;
        e.send.queue_id = (uint8_t)b->in_queue;
        e.send.sched_type = b->ordered ? SCHED_ORDERED : SCHED_UNORDERED;
        v[i].send_begin = now_ns();
        if (send_one(b, b->tx, &e, false, deadline, &v[i].send_retries)) return -1;
        v[i].send_end = now_ns();
        if (recv_one(b, b->worker[i], &e, deadline, &b->worker_owed[i])) return -1;
        v[i].input_recv = now_ns();
        if (e.recv.udata64 != base + i || e.recv.udata16 != TAG ||
            e.recv.queue_id != b->in_queue ||
            e.recv.sched_type != (b->ordered ? SCHED_ORDERED : SCHED_UNORDERED)) {
            fprintf(stderr, "Input event payload/queue/scheduling mismatch\n");
            return -1;
        }
        if (dlb_disable_port_sched(b->worker[i]))
            return api_error("disable worker scheduling");
    }
    /* Each port has just one outstanding event: reversing PORTS is legal. */
    for (forward_rank = 0; forward_rank < b->batch; ++forward_rank) {
        i = o->submission_order ? forward_rank : b->batch - 1U - forward_rank;
        if (i == 0 && o->hold_us) {
            /* Check downstream visibility while the first input is still held. */
            uint64_t stop = now_ns() + (uint64_t)o->hold_us * UINT64_C(1000);
            while (now_ns() < stop) {
                int n;
                if (active(b, deadline, "poll output before final forward")) return -1;
                if (rank == b->batch - 1) continue;
                n = dlb_recv(b->sink, 1, false, &e);
                if (n < 0) return api_error("poll output before final forward");
                if (!n) continue;
                ++b->sink_owed;
                if (record_output(b, &e, v, base, rank, b->batch - 1)) return -1;
                ++rank;
            }
        }
        memset(&e, 0, sizeof(e));
        e.send.udata64 = base + i;
        e.send.udata16 = TAG;
        e.send.queue_id = (uint8_t)b->out_queue;
        e.send.sched_type = SCHED_UNORDERED;
        v[i].forward_rank = forward_rank;
        v[i].forward_begin = now_ns();
        if (send_one(b, b->worker[i], &e, true, deadline, &v[i].forward_retries))
            return -1;
        --b->worker_owed[i];
        v[i].forward_end = now_ns();
    }
    for (; rank < b->batch; ++rank) {
        if (recv_one(b, b->sink, &e, deadline, &b->sink_owed)) return -1;
        if (record_output(b, &e, v, base, rank, b->batch)) return -1;
    }
    if (empty_sink(b) || active(b, deadline, "finish trial")) return -1;
    cpu_end = sched_getcpu();
    measured_hold_ns = o->submission_order ? 0 : v[0].forward_begin - v[1].forward_end;
    for (i = 0; i < b->batch; ++i)
        if (v[i].output_rank != i) matches = false;
    for (i = 0; i < b->batch; ++i) {
        if (fprintf(csv,
            "%u,%s,%d,%d,%u,%u,%d,%u,%u,%d,%d,%" PRIu64 ",%" PRIu64
            ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
            ",%" PRIu64 ",%u,%u,%u,%u,%s,%u,%" PRIu64 "\n",
            t, b->ordered ? "ordered" : "unordered", o->device, b->domain_id,
            b->batch, i, b->worker_id[i], v[i].forward_rank, v[i].output_rank,
            cpu_begin, cpu_end, v[i].send_begin - origin, v[i].send_end - origin,
            v[i].input_recv - origin, v[i].forward_begin - origin,
            v[i].forward_end - origin, v[i].output_recv - origin,
            v[i].output_recv - v[i].send_begin,
            v[i].output_recv - v[i].forward_end,
            v[i].send_retries, v[i].forward_retries, v[i].forwards_at_receive,
            (unsigned)matches, o->submission_order ? "submission" : "reverse",
            o->hold_us, measured_hold_ns) < 0)
            return api_error("write CSV");
    }
    if (fflush(csv)) return api_error("flush CSV");
    if (b->ordered && !matches) {
        fprintf(stderr, "Ordered output did not restore input order; trial %u is invalid\n", t);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct options o;
    struct bench b;
    struct sigaction action = {0};
    FILE *csv;
    unsigned mode, t;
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
    csv = fopen(o.csv, "wx");
    if (!csv) { perror("create new CSV"); return EXIT_FAILURE; }
    if (fprintf(csv,
        "trial,mode,device,domain,batch,event_id,worker_port,forward_rank,output_rank,"
        "cpu_begin,cpu_end,send_begin_ns,send_end_ns,input_recv_ns,forward_begin_ns,"
        "forward_end_ns,output_recv_ns,end_to_end_ns,forward_return_to_recv_ns,"
        "send_retries,forward_retries,forwards_at_receive,matches_input_order,"
        "forward_order,hold_us,measured_hold_ns\n") < 0 || fflush(csv)) {
        perror("write CSV header"); fclose(csv); return EXIT_FAILURE;
    }
    for (mode = 0; mode < 2 && result == EXIT_SUCCESS; ++mode) {
        bool ordered = mode == 0;
        if (strcmp(o.mode, "both") &&
            strcmp(o.mode, ordered ? "ordered" : "unordered")) continue;
        if (interrupted) { result = EXIT_FAILURE; break; }
        if (setup(&b, &o, ordered)) {
            result = EXIT_FAILURE;
        } else {
            for (t = 0; t < o.trials; ++t) {
                if (trial(&b, &o, t, csv)) { result = EXIT_FAILURE; break; }
            }
            if (result == EXIT_SUCCESS)
                fprintf(stderr, "%s: %u complete trials; payloads validated%s\n",
                        ordered ? "ordered" : "unordered", o.trials,
                        ordered ? "; restored order validated" : "; no order guarantee asserted");
        }
        if (cleanup(&b)) result = EXIT_FAILURE;
    }
    if (fclose(csv)) { perror("close CSV"); result = EXIT_FAILURE; }
    if (result != EXIT_SUCCESS)
        fprintf(stderr, "Run incomplete; retain CSV with this failure log, not as a successful run.\n");
    return result;
}
