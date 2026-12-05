/* Experiment 6. Intel DLB 2.0 physical function, libdlb 8.14.0.
 * Fill one private queue with scheduling disabled, then enable it and drain.
 * A libdlb send refusal indicates software credit exhaustion.
 */
#define _GNU_SOURCE
#include <dlb.h>
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* DLB 8.14.0 UAPI selectors and DLB 2.0 enqueue-count register masks. */
#define WAITING_LDB 0x10006U
#define WAITING_DIR 0x30003U
#define MASK_LDB 0x3fffU
#define MASK_DIR 0x1fffU
#define CQ_DEPTH 8U
#define UNUSED_CREDITS 64U
#define TAG UINT64_C(0xd1b6000000000000)
#define SAMPLE_NS UINT64_C(50000)
#define SETTLE_NS UINT64_C(5000000)

static volatile sig_atomic_t interrupted;

struct trial {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t producer, consumer;
    int domain_id, queue_id, sn_group;
    unsigned sn, owed;
    bool directed;
    atomic_int alert;
};

static int error(const char *operation)
{
    fprintf(stderr, "%s: %s\n", operation, strerror(errno));
    return -1;
}

static void on_signal(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

static void on_alert(dlb_alert_t *alert, int domain_id, void *arg)
{
    struct trial *t = arg;
    (void)domain_id;
    if (alert->id != DLB_ALERT_DOMAIN_RESET)
        atomic_store(&t->alert, (int)alert->id + 1);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int active(struct trial *t, uint64_t deadline)
{
    int alert = atomic_load(&t->alert);
    if (!interrupted && !alert && now_ns() < deadline)
        return 0;
    if (alert)
        fprintf(stderr, "DLB domain alert: %d\n", alert - 1);
    else
        fprintf(stderr, "%s\n", interrupted ? "interrupted" : "trial timed out");
    return -1;
}

static void resources(const char *phase, const dlb_resources_t *r)
{
    fprintf(stderr, "%s: domains=%u ldb_queues=%u ldb_ports=%u dir_ports=%u "
            "ldb_credits=%u contiguous_ldb=%u dir_credits=%u contiguous_dir=%u "
            "sn_slots=%u,%u\n", phase, r->num_sched_domains, r->num_ldb_queues,
            r->num_ldb_ports, r->num_dir_ports, r->num_ldb_credits,
            r->max_contiguous_ldb_credits, r->num_dir_credits,
            r->max_contiguous_dir_credits, r->num_sn_slots[0], r->num_sn_slots[1]);
}

static int setup(struct trial *t, int device, unsigned credits)
{
    dlb_dev_cap_t cap = {0};
    dlb_resources_t r = {0};
    dlb_create_sched_domain_t d = {0};
    dlb_create_ldb_queue_t q = {0};
    dlb_create_port_t p = {0};
    int ldb_pool, dir_pool, port;

    if (dlb_open(device, &t->dev)) return error("dlb_open");
    if (dlb_get_dev_capabilities(t->dev, &cap)) return error("get capabilities");
    if (cap.combined_credits) {
        fprintf(stderr, "This experiment requires separate DLB 2.0 credit pools\n");
        return -1;
    }
    if (dlb_get_num_resources(t->dev, &r)) return error("get available resources");
    resources("before", &r);
    d.num_ldb_credit_pools = d.num_dir_credit_pools = 1;
    d.num_ldb_credits = t->directed ? UNUSED_CREDITS : credits;
    d.num_dir_credits = t->directed ? credits : UNUSED_CREDITS;
    d.num_ldb_ports = t->directed ? 1 : 2;
    d.num_ldb_event_state_entries = d.num_ldb_ports * (2 * CQ_DEPTH);
    d.num_dir_ports = t->directed ? 1 : 0;
    d.num_ldb_queues = t->directed ? 0 : 1;
    if (d.num_ldb_credits > r.max_contiguous_ldb_credits ||
        d.num_dir_credits > r.max_contiguous_dir_credits) {
        fprintf(stderr, "Requested credits are unavailable\n");
        return -1;
    }
    if (!t->directed) {
        for (unsigned i = 0; i < 2; ++i) {
            if (r.num_sn_slots[i]) {
                if (dlb_get_ldb_sequence_number_allocation(t->dev, i, &t->sn))
                    return error("read sequence number allocation");
                d.num_sn_slots[i] = 1;
                t->sn_group = (int)i;
                break;
            }
        }
        if (!t->sn) {
            fprintf(stderr, "No ordered sequence number slots available\n");
            return -1;
        }
    }

    t->domain_id = dlb_create_sched_domain(t->dev, &d);
    if (t->domain_id < 0) return error("create private scheduling domain");
    t->domain = dlb_attach_sched_domain(t->dev, t->domain_id);
    if (!t->domain) return error("attach domain");
    ldb_pool = dlb_create_ldb_credit_pool(t->domain, (int)d.num_ldb_credits);
    if (ldb_pool < 0) return error("create LDB credit pool");
    dir_pool = dlb_create_dir_credit_pool(t->domain, (int)d.num_dir_credits);
    if (dir_pool < 0) return error("create directed credit pool");
    p.cq_depth = CQ_DEPTH;
    p.num_ldb_event_state_entries = 2 * CQ_DEPTH;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    p.ldb_credit_pool_id = (uint32_t)ldb_pool;
    p.dir_credit_pool_id = (uint32_t)dir_pool;
    port = dlb_create_ldb_port(t->domain, &p);
    if (port < 0) return error("create producer port");
    t->producer = dlb_attach_ldb_port(t->domain, port);
    if (!t->producer) return error("attach producer port");

    q.num_sequence_numbers = t->sn;
    t->queue_id = t->directed ? dlb_create_dir_queue(t->domain, -1)
                              : dlb_create_ldb_queue(t->domain, &q);
    if (t->queue_id < 0) return error("create input queue");
    if (t->directed) p.num_ldb_event_state_entries = 0;
    port = t->directed ? dlb_create_dir_port(t->domain, &p, t->queue_id)
                       : dlb_create_ldb_port(t->domain, &p);
    if (port < 0) return error("create consumer port");
    t->consumer = t->directed ? dlb_attach_dir_port(t->domain, port)
                              : dlb_attach_ldb_port(t->domain, port);
    if (!t->consumer) return error("attach consumer port");
    if (!t->directed && dlb_link_queue(t->consumer, t->queue_id, 0))
        return error("link consumer to ordered queue");
    if (dlb_launch_domain_alert_thread(t->domain, on_alert, t))
        return error("launch domain alert thread");
    if (dlb_start_sched_domain(t->domain)) return error("start domain");
    if (dlb_disable_port_sched(t->consumer)) return error("pause consumer scheduling");
    fprintf(stderr, "domain=%d queue=%d consumer=%d sn_group=%d sn=%u cpu=%d\n",
            t->domain_id, t->queue_id, port, t->sn_group, t->sn, sched_getcpu());
    return 0;
}

static int cleanup(struct trial *t)
{
    dlb_resources_t r;
    int failed = 0;

    if (t->owed && dlb_release(t->consumer, t->owed) != (int)t->owed)
        failed = error("cleanup release");
    if (t->consumer && dlb_detach_port(t->consumer)) failed = error("detach consumer");
    if (t->producer && dlb_detach_port(t->producer)) failed = error("detach producer");
    if (t->domain && dlb_detach_sched_domain(t->domain)) failed = error("detach domain");
    if (t->domain_id >= 0 && dlb_reset_sched_domain(t->dev, t->domain_id))
        failed = error("reset private domain");
    if (t->dev) {
        if (dlb_get_num_resources(t->dev, &r))
            failed = error("get resources after cleanup");
        else
            resources("after", &r);
        if (dlb_close(t->dev)) failed = error("close DLB device");
    }
    return failed;
}

/* Check that occupancy agrees with the number sent after two samples.
 * The largest permitted offer stays below both counter masks.
 */
static int sample_waiting(struct trial *t, unsigned expected, uint64_t deadline,
                          unsigned *waiting)
{
    const struct timespec interval = {.tv_nsec = SAMPLE_NS};
    uint64_t settle_deadline = now_ns() + SETTLE_NS;
    unsigned matches = 0;

    do {
        uint64_t raw;
        if (active(t, deadline)) return -1;
        if (dlb_get_xstats(t->dev, t->directed ? WAITING_DIR : WAITING_LDB, t->queue_id, &raw))
            return error("read queue waiting count");
        *waiting = (unsigned)(raw & (t->directed ? MASK_DIR : MASK_LDB));
        matches = *waiting == expected ? matches + 1 : 0;
        if (matches == 2) return 0;
        nanosleep(&interval, NULL);
    } while (now_ns() < settle_deadline);
    return 1;
}

static int fill_and_drain(struct trial *t, unsigned credits, unsigned bound,
                          unsigned step)
{
    uint64_t deadline = now_ns() + UINT64_C(2000000000);
    dlb_event_t event = {0};
    unsigned attempted = 0, accepted = 0, drained = 0, waiting;
    unsigned waiting_at_stop;
    const char *stop = "offered_bound";
    int status = sample_waiting(t, 0, deadline, &waiting);

    if (status) {
        fprintf(stderr, "Could not verify zero queue occupancy before fill\n");
        return -1;
    }
    printf("phase,credits,attempted,accepted,waiting,drained,stop\n");
    printf("fill,%u,0,0,0,0,\n", credits);
    event.send.queue_id = t->queue_id;
    event.send.sched_type = t->directed ? SCHED_DIRECTED : SCHED_ORDERED;
    while (accepted < bound) {
        if (active(t, deadline)) return -1;
        event.send.udata64 = TAG + accepted;
        ++attempted;
        int n = dlb_send(t->producer, 1, &event);
        if (n < 0) return error("send");
        accepted += (unsigned)n;
        if (n && accepted % step && accepted != bound) continue;
        status = sample_waiting(t, accepted, deadline, &waiting);
        if (status < 0) return -1;
        if (status) stop = "occupancy_mismatch";
        else if (!n) stop = "software_credit_refusal";
        printf("fill,%u,%u,%u,%u,0,\n", credits, attempted, accepted, waiting);
        if (status || !n) break;
    }
    waiting_at_stop = waiting;
    if (dlb_enable_port_sched(t->consumer)) return error("resume consumer scheduling");
    while (drained < accepted) {
        if (active(t, deadline)) return -1;
        int n = dlb_recv(t->consumer, 1, false, &event);
        if (n < 0) return error("receive");
        if (!n) continue;
        if (!t->directed) ++t->owed;
        if (event.recv.error || event.recv.udata64 != TAG + drained ||
            (!t->directed && (event.recv.queue_id != t->queue_id ||
                            event.recv.sched_type != SCHED_ORDERED))) {
            fprintf(stderr, "Bad or out-of-order event at index %u: payload=%" PRIx64 "\n",
                    drained, event.recv.udata64);
            return -1;
        }
        if (!t->directed) {
            if (dlb_release(t->consumer, 1) != 1) return error("release");
            --t->owed;
        }
        ++drained;
    }
    if (sample_waiting(t, 0, deadline, &waiting) ||
        dlb_recv(t->consumer, 1, false, &event) != 0 || active(t, deadline)) {
        fprintf(stderr, "Queue was not empty after the expected drain\n");
        return -1;
    }
    printf("final,%u,%u,%u,%u,%u,%s\n", credits, attempted, accepted,
           waiting_at_stop, drained, stop);
    return status ? -1 : 0;
}

static int number(const char *s, unsigned max, unsigned *value)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (!*s || *end || errno || n > max) return -1;
    *value = (unsigned)n;
    return 0;
}

int main(int argc, char **argv)
{
    struct trial t = {.domain_id = -1, .sn_group = -1};
    struct sigaction handler = {.sa_handler = on_signal};
    unsigned device, cpu, credits, bound, step;
    cpu_set_t affinity;

    if (argc != 7 || (strcmp(argv[1], "ordered") && strcmp(argv[1], "directed")) ||
        number(argv[2], 15, &device) || number(argv[3], CPU_SETSIZE - 1, &cpu) ||
        number(argv[4], 8192, &credits) || !credits ||
        number(argv[5], 8193, &bound) || !bound ||
        number(argv[6], 8192, &step) || !step ||
        (!strcmp(argv[1], "directed") && (credits > 4096 || bound > 4097))) {
        fprintf(stderr, "Usage: %s ordered|directed DEVICE CPU CREDITS MAX_OFFER STEP\n",
                argv[0]);
        return 2;
    }
    t.directed = !strcmp(argv[1], "directed");
    atomic_init(&t.alert, 0);
    sigemptyset(&handler.sa_mask);
    if (sigaction(SIGINT, &handler, NULL) || sigaction(SIGTERM, &handler, NULL))
        return error("set signal handlers") != 0;
    CPU_ZERO(&affinity);
    CPU_SET(cpu, &affinity);
    if (sched_setaffinity(0, sizeof(affinity), &affinity))
        return error("pin to selected CPU") != 0;
    int result = setup(&t, (int)device, credits);
    if (!result) result = fill_and_drain(&t, credits, bound, step);
    int cleanup_result = cleanup(&t);
    if (active(&t, UINT64_MAX)) result = -1;
    return result || cleanup_result || fflush(stdout) ? 1 : 0;
}
