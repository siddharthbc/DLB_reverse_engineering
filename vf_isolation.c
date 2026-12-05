/*
 * Experiment 8. Intel DLB 2.0, libdlb 8.14.0.
 *
 * Test whether hardware device isolation (separate PFs or VFs) prevents
 * the cross-domain counter read demonstrated in experiment 5a.
 *
 * Two roles:
 *   victim   — opens DEVICE_A, creates a domain with an ordered queue,
 *              enqueues a known number of events (consumer paused), holds
 *              that state, writes an info file, then waits for a stop file.
 *
 *   observer — opens DEVICE_B (a different PF or VF), creates its own
 *              domain, then sweeps dlb_get_xstats across all queue and
 *              port IDs on DEVICE_B.  Records which IDs are readable and
 *              whether any counter reflects the victim's known occupancy.
 *
 * If the observer on device B cannot see the victim's counters on device A,
 * device-level isolation (PF or VF) blocks the channel.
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
#include <unistd.h>

#define CQ_DEPTH        8U
#define TAG             UINT64_C(0xd1b8000000000000)
#define PARKED_EVENTS   48U
#define MAX_QUEUE_ID    32U
#define MAX_PORT_ID     64U

#define STAT_QUEUE_INFLIGHT_COUNT 0x10000U
#define STAT_QUEUE_INFLIGHT_LIMIT 0x10001U
#define STAT_QUEUE_WAITING_COUNT  0x10006U
#define STAT_PORT_INFLIGHT_COUNT  0x20003U

static volatile sig_atomic_t interrupted;
static void on_signal(int s) { (void)s; interrupted = 1; }

static int err(const char *op)
{
    fprintf(stderr, "%s: %s\n", op, strerror(errno));
    return -1;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void on_alert(dlb_alert_t *a, int dom, void *arg)
{
    (void)dom;
    if (a->id != DLB_ALERT_DOMAIN_RESET)
        *(volatile int *)arg = (int)a->id + 1;
}

static int64_t read_stat(dlb_hdl_t dev, uint32_t sel, uint32_t id, int *e)
{
    uint64_t v;
    *e = 0;
    if (dlb_get_xstats(dev, sel, id, &v)) { *e = errno; return -1; }
    return (int64_t)v;
}

/* ------------------------------------------------------------------ victim */
static int run_victim(int device, int cpu, const char *info_path,
                      const char *stop_path)
{
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t producer, consumer;
    volatile int alert_flag = 0;
    int domain_id, queue_id, consumer_id;

    if (dlb_open(device, &dev)) return err("victim: dlb_open");

    dlb_resources_t r = {0};
    dlb_get_num_resources(dev, &r);

    dlb_create_sched_domain_t d = {0};
    d.num_ldb_queues = 1;
    d.num_ldb_ports = 2;
    d.num_ldb_credit_pools = 1;
    d.num_dir_credit_pools = 1;
    d.num_ldb_credits = 256;
    d.num_dir_credits = 64;
    d.num_ldb_event_state_entries = 2 * 2 * CQ_DEPTH;
    for (unsigned i = 0; i < 2; ++i) {
        if (r.num_sn_slots[i]) {
            d.num_sn_slots[i] = 1;
            break;
        }
    }

    domain_id = dlb_create_sched_domain(dev, &d);
    if (domain_id < 0) return err("victim: create domain");
    domain = dlb_attach_sched_domain(dev, domain_id);
    if (!domain) return err("victim: attach domain");

    int ldb_pool = dlb_create_ldb_credit_pool(domain, 256);
    int dir_pool = dlb_create_dir_credit_pool(domain, 64);
    if (ldb_pool < 0 || dir_pool < 0) return err("victim: create credit pool");

    unsigned sn = 0;
    dlb_get_ldb_sequence_number_allocation(dev, 0, &sn);
    dlb_create_ldb_queue_t q = {0};
    q.num_sequence_numbers = sn;
    queue_id = dlb_create_ldb_queue(domain, &q);
    if (queue_id < 0) return err("victim: create queue");

    dlb_create_port_t p = {0};
    p.cq_depth = CQ_DEPTH;
    p.num_ldb_event_state_entries = 2 * CQ_DEPTH;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    p.ldb_credit_pool_id = (uint32_t)ldb_pool;
    p.dir_credit_pool_id = (uint32_t)dir_pool;

    int prod_id = dlb_create_ldb_port(domain, &p);
    if (prod_id < 0) return err("victim: create producer port");
    producer = dlb_attach_ldb_port(domain, prod_id);
    if (!producer) return err("victim: attach producer");

    consumer_id = dlb_create_ldb_port(domain, &p);
    if (consumer_id < 0) return err("victim: create consumer port");
    consumer = dlb_attach_ldb_port(domain, consumer_id);
    if (!consumer) return err("victim: attach consumer");
    if (dlb_link_queue(consumer, queue_id, 0)) return err("victim: link queue");

    if (dlb_launch_domain_alert_thread(domain, on_alert, (void *)&alert_flag))
        return err("victim: alert thread");
    if (dlb_start_sched_domain(domain)) return err("victim: start domain");
    if (dlb_disable_port_sched(consumer)) return err("victim: disable consumer");

    /* Enqueue PARKED_EVENTS events */
    unsigned accepted = 0;
    dlb_event_t ev = {0};
    ev.send.queue_id = (uint8_t)queue_id;
    ev.send.sched_type = SCHED_ORDERED;
    for (unsigned i = 0; i < PARKED_EVENTS && !interrupted; ++i) {
        ev.send.udata64 = TAG + i;
        for (int tries = 0; tries < 1000; ++tries) {
            int n = dlb_send(producer, 1, &ev);
            if (n == 1) { ++accepted; break; }
            if (n < 0 || alert_flag) { err("victim: send"); goto cleanup; }
        }
    }

    /* Write info file */
    FILE *info = fopen(info_path, "w");
    if (info) {
        fprintf(info, "device=%d domain=%d queue=%d consumer=%d "
                "parked=%u sn=%u cpu=%d\n",
                device, domain_id, queue_id, consumer_id, accepted, sn, cpu);
        fclose(info);
    }
    fprintf(stderr, "victim: device=%d domain=%d queue=%d parked=%u — waiting for stop file\n",
            device, domain_id, queue_id, accepted);

    /* Wait for stop file or interrupt */
    while (!interrupted && access(stop_path, F_OK) != 0)
        usleep(50000);

cleanup:
    dlb_enable_port_sched(consumer);
    /* Drain */
    unsigned drained = 0;
    uint64_t deadline = now_ns() + UINT64_C(5000000000);
    while (drained < accepted && now_ns() < deadline && !alert_flag) {
        int n = dlb_recv(consumer, 1, false, &ev);
        if (n == 1) {
            dlb_release(consumer, 1);
            ++drained;
        }
    }
    fprintf(stderr, "victim: drained %u/%u\n", drained, accepted);

    dlb_detach_port(consumer);
    dlb_detach_port(producer);
    dlb_detach_sched_domain(domain);
    dlb_reset_sched_domain(dev, domain_id);
    dlb_close(dev);
    unlink(info_path);
    return (drained == accepted) ? 0 : 1;
}

/* ---------------------------------------------------------------- observer */
static int run_observer(int device, int cpu, const char *info_path,
                        const char *stop_path, const char *sweep_csv,
                        int victim_device)
{
    dlb_hdl_t dev;
    int victim_queue = -1, victim_parked = -1;

    (void)cpu;
    /* Wait for victim's info file */
    fprintf(stderr, "observer: waiting for victim info at %s\n", info_path);
    while (!interrupted && access(info_path, F_OK) != 0)
        usleep(50000);
    if (interrupted) return 1;
    usleep(200000);

    /* Parse victim info */
    FILE *f = fopen(info_path, "r");
    if (f) {
        int vd, vdom, vq, vc, vp;
        unsigned vsn;
        if (fscanf(f, "device=%d domain=%d queue=%d consumer=%d parked=%d sn=%u",
                   &vd, &vdom, &vq, &vc, &vp, &vsn) >= 5) {
            victim_queue = vq;
            victim_parked = vp;
        }
        fclose(f);
    }
    fprintf(stderr, "observer: victim queue=%d parked=%d, observer device=%d\n",
            victim_queue, victim_parked, device);

    /* Open observer's device */
    if (dlb_open(device, &dev)) return err("observer: dlb_open");

    /* Create a minimal domain on the observer's device (positive control) */
    dlb_create_sched_domain_t d = {0};
    d.num_ldb_queues = 1;
    d.num_ldb_ports = 1;
    d.num_ldb_credit_pools = 1;
    d.num_dir_credit_pools = 1;
    d.num_ldb_credits = 64;
    d.num_dir_credits = 64;
    d.num_ldb_event_state_entries = 2 * CQ_DEPTH;

    int dom_id = dlb_create_sched_domain(dev, &d);
    if (dom_id < 0) { err("observer: create domain"); dlb_close(dev); return 1; }
    dlb_domain_hdl_t domain = dlb_attach_sched_domain(dev, dom_id);

    int own_queue = -1;
    if (domain) {
        int pool = dlb_create_ldb_credit_pool(domain, 64);
        dlb_create_dir_credit_pool(domain, 64);
        if (pool >= 0) {
            dlb_create_ldb_queue_t q = {0};
            own_queue = dlb_create_ldb_queue(domain, &q);
        }
    }

    /* Sweep all queue IDs on this device */
    FILE *csv = fopen(sweep_csv, "w");
    if (!csv) { err("observer: open sweep CSV"); goto done; }
    fprintf(csv, "observer_device,victim_device,scope,id,is_own,is_victim_queue,"
            "errno,inflight_limit,inflight_count,waiting_count\n");

    unsigned readable = 0, victim_hit = 0;
    bool same_device = (device == victim_device);

    for (unsigned id = 0; id < MAX_QUEUE_ID; ++id) {
        int e_lim, e_cnt, e_wait;
        int64_t lim = read_stat(dev, STAT_QUEUE_INFLIGHT_LIMIT, id, &e_lim);
        int64_t cnt = read_stat(dev, STAT_QUEUE_INFLIGHT_COUNT, id, &e_cnt);
        int64_t wait = read_stat(dev, STAT_QUEUE_WAITING_COUNT, id, &e_wait);
        int is_own = ((int)id == own_queue) ? 1 : 0;
        int is_victim = (same_device && (int)id == victim_queue) ? 1 : 0;
        if (!e_lim || !e_cnt || !e_wait) ++readable;
        if (is_victim && (!e_cnt || !e_wait) && (cnt > 0 || wait > 0)) ++victim_hit;
        fprintf(csv, "%d,%d,queue,%u,%d,%d,%d,%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                device, victim_device, id, is_own, is_victim,
                e_cnt ? e_cnt : e_lim, lim, cnt, wait);
    }

    for (unsigned id = 0; id < MAX_PORT_ID; ++id) {
        int e_cnt;
        int64_t cnt = read_stat(dev, STAT_PORT_INFLIGHT_COUNT, id, &e_cnt);
        fprintf(csv, "%d,%d,port,%u,0,0,%d,-1,%" PRId64 ",-1\n",
                device, victim_device, id, e_cnt, cnt);
    }

    fclose(csv);

    fprintf(stderr, "observer: %u/%u queue IDs readable on device %d\n",
            readable, MAX_QUEUE_ID, device);
    if (same_device)
        fprintf(stderr, "observer: victim queue %d visible=%s (expected: yes for same-PF)\n",
                victim_queue, victim_hit ? "YES" : "no");
    else
        fprintf(stderr, "observer: victim queue %d counters visible on device %d: %s\n",
                victim_queue, device, victim_hit ? "YES (leak!)" : "NO (isolated)");

    printf("result: observer_dev=%d victim_dev=%d same_device=%d "
           "readable_queues=%u victim_queue=%d victim_visible=%d "
           "victim_parked=%d\n",
           device, victim_device, same_device ? 1 : 0,
           readable, victim_queue, victim_hit, victim_parked);

done:
    if (domain) {
        dlb_detach_sched_domain(domain);
        dlb_reset_sched_domain(dev, dom_id);
    }
    dlb_close(dev);

    /* Signal victim to stop */
    FILE *stop = fopen(stop_path, "w");
    if (stop) { fprintf(stop, "done\n"); fclose(stop); }

    return 0;
}

/* ------------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (argc < 6) {
        fprintf(stderr,
            "Usage:\n"
            "  %s victim  DEVICE CPU INFO_FILE STOP_FILE\n"
            "  %s observer DEVICE CPU INFO_FILE STOP_FILE SWEEP_CSV VICTIM_DEVICE\n",
            argv[0], argv[0]);
        return 2;
    }

    int device = atoi(argv[2]);
    int cpu = atoi(argv[3]);
    const char *info = argv[4];
    const char *stop = argv[5];

    if (cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        sched_setaffinity(0, sizeof(set), &set);
    }

    if (!strcmp(argv[1], "victim"))
        return run_victim(device, cpu, info, stop);

    if (!strcmp(argv[1], "observer") && argc >= 8) {
        const char *sweep_csv = argv[6];
        int victim_dev = atoi(argv[7]);
        return run_observer(device, cpu, info, stop, sweep_csv, victim_dev);
    }

    fprintf(stderr, "Unknown role: %s\n", argv[1]);
    return 2;
}
