/*
 * Experiment 9. Intel DLB 2.0, libdlb 8.14.0.
 *
 * Test whether the atomic (LOCKID) scheduling mode exposes additional
 * cross-domain leakage surfaces.  The DLB hardware uses a device-global flow
 * table (the LOCKID table) to pin atomic events by flow_id to a specific
 * consumer port.  The driver exposes atomic-specific per-queue xstats —
 * ATM_ACTIVE (0x10002), ATM_DEPTH_THRSH (0x10003), ATQ_ENQ_CNT (0x10005),
 * ATM_TOT_ENQ (0x10009) — in addition to the inflight/enqueue counters
 * tested in experiment 5a.
 *
 * Three roles, run as separate processes on one authorized host:
 *
 *   victim   — creates a domain with a queue configured for atomic scheduling
 *              (no sequence numbers), parks PARKED_EVENTS events using
 *              SCHED_ATOMIC with known flow IDs, writes an info file, then
 *              waits for a stop file.
 *
 *   observer — creates its own domain on the same device, then sweeps ALL
 *              known xstats selectors (11 queue-level, 4 port-level) across
 *              the full ID space.  Records which selectors are readable
 *              cross-domain and whether atomic-specific counters reflect the
 *              victim's state.
 *
 *   flowtest — standalone flow-pinning characterization: sends events with
 *              distinct flow IDs to an atomic queue with multiple consumers,
 *              records the hardware's flow-to-port mapping.
 *
 * Each process uses only its own synthetic events and its own scheduling
 * domain.  The observer only reads counters; it never sends work to another
 * domain's queue.  No device-wide setting changes.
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
#define TAG             UINT64_C(0xd1b9000000000000)
#define PARKED_EVENTS   48U
#define NUM_FLOWS       16U
#define NUM_CONSUMERS   4U
#define FLOW_CYCLES     3U
#define MAX_QUEUE_ID    32U
#define MAX_PORT_ID     64U

/* Queue-level xstats selectors (LDB_QUEUE_XSTATS base = 0x10000).
 * Discovered from dlb2_user.h enum dlb2_ldb_queue_xstats. */
static const struct { uint32_t sel; const char *name; } queue_stats[] = {
    {0x10000, "inflight_count"},
    {0x10001, "inflight_limit"},
    {0x10002, "atm_active"},
    {0x10003, "atm_depth_thrsh"},
    {0x10004, "nalb_depth_thrsh"},
    {0x10005, "atq_enq_cnt"},
    {0x10006, "ldb_enq_cnt"},
    {0x10007, "ord_qid_sn"},
    {0x10008, "naldb_tot_enq"},
    {0x10009, "atm_tot_enq"},
    {0x1000a, "dir_tot_enq"},
};
#define NUM_QUEUE_STATS (sizeof(queue_stats) / sizeof(queue_stats[0]))

/* Port-level xstats selectors (LDB_PORT_XSTATS base = 0x20000). */
static const struct { uint32_t sel; const char *name; } port_stats[] = {
    {0x20000, "cq_depth"},
    {0x20001, "cq_token_count"},
    {0x20002, "cq_token_depth_sel"},
    {0x20003, "cq_inflight_count"},
};
#define NUM_PORT_STATS (sizeof(port_stats) / sizeof(port_stats[0]))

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

    (void)cpu;
    if (dlb_open(device, &dev)) return err("victim: dlb_open");

    dlb_create_sched_domain_t d = {0};
    d.num_ldb_queues = 1;
    d.num_ldb_ports = 2;
    d.num_ldb_credit_pools = 1;
    d.num_dir_credit_pools = 1;
    d.num_ldb_credits = 256;
    d.num_dir_credits = 64;
    d.num_ldb_event_state_entries = 2 * 2 * CQ_DEPTH;

    domain_id = dlb_create_sched_domain(dev, &d);
    if (domain_id < 0) return err("victim: create domain");
    domain = dlb_attach_sched_domain(dev, domain_id);
    if (!domain) return err("victim: attach domain");

    int ldb_pool = dlb_create_ldb_credit_pool(domain, 256);
    int dir_pool = dlb_create_dir_credit_pool(domain, 64);
    if (ldb_pool < 0 || dir_pool < 0) return err("victim: create credit pool");

    dlb_create_ldb_queue_t q = {0};
    q.num_sequence_numbers = 0;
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

    unsigned accepted = 0;
    dlb_event_t ev = {0};
    ev.send.queue_id = (uint8_t)queue_id;
    ev.send.sched_type = SCHED_ATOMIC;
    for (unsigned i = 0; i < PARKED_EVENTS && !interrupted; ++i) {
        ev.send.flow_id = (uint16_t)(i % NUM_FLOWS);
        ev.send.udata64 = TAG + i;
        for (int tries = 0; tries < 1000; ++tries) {
            int n = dlb_send(producer, 1, &ev);
            if (n == 1) { ++accepted; break; }
            if (n < 0 || alert_flag) { err("victim: send"); goto cleanup; }
        }
    }

    int e;
    int64_t v_inflight   = read_stat(dev, 0x10000, (uint32_t)queue_id, &e);
    int64_t v_atm_active = read_stat(dev, 0x10002, (uint32_t)queue_id, &e);
    int64_t v_atq_enq    = read_stat(dev, 0x10005, (uint32_t)queue_id, &e);
    int64_t v_ldb_enq    = read_stat(dev, 0x10006, (uint32_t)queue_id, &e);
    int64_t v_atm_tot    = read_stat(dev, 0x10009, (uint32_t)queue_id, &e);

    FILE *info = fopen(info_path, "w");
    if (info) {
        fprintf(info, "device=%d domain=%d queue=%d consumer=%d "
                "parked=%u flows=%u sched=atomic cpu=%d "
                "inflight=%" PRId64 " atm_active=%" PRId64 " atq_enq=%" PRId64
                " ldb_enq=%" PRId64 " atm_tot_enq=%" PRId64 "\n",
                device, domain_id, queue_id, consumer_id,
                accepted, NUM_FLOWS, cpu,
                v_inflight, v_atm_active, v_atq_enq, v_ldb_enq, v_atm_tot);
        fclose(info);
    }
    fprintf(stderr,
            "victim: device=%d domain=%d queue=%d parked=%u flows=%u\n"
            "  own counters: inflight=%" PRId64 " atm_active=%" PRId64
            " atq_enq=%" PRId64 " ldb_enq=%" PRId64 " atm_tot_enq=%" PRId64
            "\n  waiting for stop file\n",
            device, domain_id, queue_id, accepted, NUM_FLOWS,
            v_inflight, v_atm_active, v_atq_enq, v_ldb_enq, v_atm_tot);

    while (!interrupted && access(stop_path, F_OK) != 0)
        usleep(50000);

cleanup:
    dlb_enable_port_sched(consumer);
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
                        const char *stop_path, const char *sweep_csv)
{
    dlb_hdl_t dev;
    int victim_queue = -1, victim_parked = -1, victim_flows = -1;

    (void)cpu;
    fprintf(stderr, "observer: waiting for victim info at %s\n", info_path);
    while (!interrupted && access(info_path, F_OK) != 0)
        usleep(50000);
    if (interrupted) return 1;
    usleep(200000);

    FILE *f = fopen(info_path, "r");
    if (f) {
        int vd, vdom, vq, vc, vp;
        unsigned vflows;
        if (fscanf(f, "device=%d domain=%d queue=%d consumer=%d "
                   "parked=%d flows=%u",
                   &vd, &vdom, &vq, &vc, &vp, &vflows) >= 5) {
            victim_queue = vq;
            victim_parked = vp;
            if (vflows > 0) victim_flows = (int)vflows;
        }
        fclose(f);
    }
    fprintf(stderr, "observer: victim queue=%d parked=%d flows=%d, "
            "observer device=%d\n",
            victim_queue, victim_parked, victim_flows, device);

    if (dlb_open(device, &dev)) return err("observer: dlb_open");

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

    int own_queue = -1, own_port = -1;
    if (domain) {
        int pool = dlb_create_ldb_credit_pool(domain, 64);
        int dpool = dlb_create_dir_credit_pool(domain, 64);
        (void)dpool;
        if (pool >= 0) {
            dlb_create_ldb_queue_t q = {0};
            own_queue = dlb_create_ldb_queue(domain, &q);
        }
        dlb_create_port_t p = {0};
        p.cq_depth = CQ_DEPTH;
        p.num_ldb_event_state_entries = 2 * CQ_DEPTH;
        p.cos_id = DLB_PORT_COS_ID_ANY;
        p.ldb_credit_pool_id = 0;
        p.dir_credit_pool_id = 0;
        own_port = dlb_create_ldb_port(domain, &p);
    }

    FILE *csv = fopen(sweep_csv, "w");
    if (!csv) { err("observer: open sweep CSV"); goto done; }
    fprintf(csv, "scope,id,selector,name,is_own,is_victim,errno,value\n");

    unsigned readable_queues = 0;
    unsigned victim_visible = 0, atm_new = 0;
    int64_t obs_inflight = -1, obs_atm_active = -1, obs_atm_tot = -1;
    int64_t obs_ldb_enq = -1, obs_atq_enq = -1;

    for (unsigned id = 0; id < MAX_QUEUE_ID; ++id) {
        int is_own = ((int)id == own_queue) ? 1 : 0;
        int is_victim = ((int)id == victim_queue) ? 1 : 0;
        int any_readable = 0;
        for (unsigned s = 0; s < NUM_QUEUE_STATS; ++s) {
            int e;
            int64_t v = read_stat(dev, queue_stats[s].sel, id, &e);
            fprintf(csv, "queue,%u,0x%05x,%s,%d,%d,%d,%" PRId64 "\n",
                    id, queue_stats[s].sel, queue_stats[s].name,
                    is_own, is_victim, e, v);
            if (!e) {
                any_readable = 1;
                if (is_victim && v > 0) {
                    ++victim_visible;
                    if (queue_stats[s].sel == 0x10000)
                        obs_inflight = v;
                    else if (queue_stats[s].sel == 0x10002)
                        { obs_atm_active = v; ++atm_new; }
                    else if (queue_stats[s].sel == 0x10005)
                        { obs_atq_enq = v; ++atm_new; }
                    else if (queue_stats[s].sel == 0x10006)
                        obs_ldb_enq = v;
                    else if (queue_stats[s].sel == 0x10009)
                        { obs_atm_tot = v; ++atm_new; }
                }
            }
        }
        if (any_readable) ++readable_queues;
    }

    for (unsigned id = 0; id < MAX_PORT_ID; ++id) {
        int is_own = ((int)id == own_port) ? 1 : 0;
        for (unsigned s = 0; s < NUM_PORT_STATS; ++s) {
            int e;
            int64_t v = read_stat(dev, port_stats[s].sel, id, &e);
            fprintf(csv, "port,%u,0x%05x,%s,%d,0,%d,%" PRId64 "\n",
                    id, port_stats[s].sel, port_stats[s].name,
                    is_own, e, v);
        }
    }

    fclose(csv);

    fprintf(stderr,
            "observer: %u/%u queue IDs readable\n"
            "observer: victim queue %d — %u selectors with non-zero values "
            "(%u atomic-specific)\n"
            "  obs_inflight=%" PRId64 " obs_atm_active=%" PRId64
            " obs_atq_enq=%" PRId64 " obs_ldb_enq=%" PRId64
            " obs_atm_tot=%" PRId64 "\n",
            readable_queues, MAX_QUEUE_ID,
            victim_queue, victim_visible, atm_new,
            obs_inflight, obs_atm_active, obs_atq_enq,
            obs_ldb_enq, obs_atm_tot);

    printf("result: device=%d readable_queues=%u victim_queue=%d "
           "victim_visible=%u victim_parked=%d victim_flows=%d "
           "atm_new=%u obs_inflight=%" PRId64 " obs_atm_active=%" PRId64
           " obs_atq_enq=%" PRId64 " obs_ldb_enq=%" PRId64
           " obs_atm_tot=%" PRId64 "\n",
           device, readable_queues, victim_queue,
           victim_visible, victim_parked, victim_flows, atm_new,
           obs_inflight, obs_atm_active, obs_atq_enq,
           obs_ldb_enq, obs_atm_tot);

done:
    if (domain) {
        dlb_detach_sched_domain(domain);
        dlb_reset_sched_domain(dev, dom_id);
    }
    dlb_close(dev);

    FILE *stop = fopen(stop_path, "w");
    if (stop) { fprintf(stop, "done\n"); fclose(stop); }

    return 0;
}

/* --------------------------------------------------------------- flowtest */
static int run_flowtest(int device, int cpu, const char *flow_csv)
{
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t producer;
    dlb_port_hdl_t consumers[NUM_CONSUMERS];
    int consumer_ids[NUM_CONSUMERS];
    volatile int alert_flag = 0;

    (void)cpu;
    if (dlb_open(device, &dev)) return err("flowtest: dlb_open");

    dlb_create_sched_domain_t d = {0};
    d.num_ldb_queues = 1;
    d.num_ldb_ports = 1 + NUM_CONSUMERS;
    d.num_ldb_credit_pools = 1;
    d.num_dir_credit_pools = 1;
    d.num_ldb_credits = 256;
    d.num_dir_credits = 64;
    d.num_ldb_event_state_entries = (1 + NUM_CONSUMERS) * 2 * CQ_DEPTH;

    int domain_id = dlb_create_sched_domain(dev, &d);
    if (domain_id < 0) return err("flowtest: create domain");
    domain = dlb_attach_sched_domain(dev, domain_id);
    if (!domain) return err("flowtest: attach domain");

    int ldb_pool = dlb_create_ldb_credit_pool(domain, 256);
    int dir_pool = dlb_create_dir_credit_pool(domain, 64);
    if (ldb_pool < 0 || dir_pool < 0) return err("flowtest: create credit pool");

    dlb_create_ldb_queue_t q = {0};
    q.num_sequence_numbers = 0;
    int queue_id = dlb_create_ldb_queue(domain, &q);
    if (queue_id < 0) return err("flowtest: create queue");

    dlb_create_port_t p = {0};
    p.cq_depth = CQ_DEPTH;
    p.num_ldb_event_state_entries = 2 * CQ_DEPTH;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    p.ldb_credit_pool_id = (uint32_t)ldb_pool;
    p.dir_credit_pool_id = (uint32_t)dir_pool;

    int prod_id = dlb_create_ldb_port(domain, &p);
    if (prod_id < 0) return err("flowtest: create producer");
    producer = dlb_attach_ldb_port(domain, prod_id);
    if (!producer) return err("flowtest: attach producer");

    for (unsigned c = 0; c < NUM_CONSUMERS; ++c) {
        consumer_ids[c] = dlb_create_ldb_port(domain, &p);
        if (consumer_ids[c] < 0) return err("flowtest: create consumer");
        consumers[c] = dlb_attach_ldb_port(domain, consumer_ids[c]);
        if (!consumers[c]) return err("flowtest: attach consumer");
        if (dlb_link_queue(consumers[c], queue_id, 0))
            return err("flowtest: link queue");
    }

    if (dlb_launch_domain_alert_thread(domain, on_alert, (void *)&alert_flag))
        return err("flowtest: alert thread");
    if (dlb_start_sched_domain(domain)) return err("flowtest: start domain");

    FILE *csv = fopen(flow_csv, "w");
    if (!csv) return err("flowtest: open CSV");
    fprintf(csv, "cycle,flow_id,consumer_index,consumer_port\n");

    unsigned total = 0, consistent = 0;
    int first_map[NUM_FLOWS];
    memset(first_map, -1, sizeof(first_map));

    for (unsigned cycle = 0; cycle < FLOW_CYCLES; ++cycle) {
        for (unsigned fl = 0; fl < NUM_FLOWS && !interrupted; ++fl) {
            dlb_event_t ev = {0};
            ev.send.queue_id = (uint8_t)queue_id;
            ev.send.sched_type = SCHED_ATOMIC;
            ev.send.flow_id = (uint16_t)fl;
            ev.send.udata64 = TAG + fl;

            for (int tries = 0; tries < 1000; ++tries) {
                int n = dlb_send(producer, 1, &ev);
                if (n == 1) break;
                if (n < 0 || alert_flag) { err("flowtest: send"); goto done; }
            }

            int found = 0;
            for (int round = 0; round < 200000 && !found && !interrupted; ++round) {
                for (unsigned c = 0; c < NUM_CONSUMERS; ++c) {
                    dlb_event_t re;
                    int n = dlb_recv(consumers[c], 1, false, &re);
                    if (n == 1) {
                        fprintf(csv, "%u,%u,%u,%d\n",
                                cycle, fl, c, consumer_ids[c]);
                        dlb_release(consumers[c], 1);
                        ++total;
                        if (first_map[fl] < 0)
                            first_map[fl] = (int)c;
                        if (first_map[fl] == (int)c)
                            ++consistent;
                        found = 1;
                        break;
                    }
                }
            }
            if (!found) {
                fprintf(stderr,
                        "flowtest: timeout receiving flow %u cycle %u\n",
                        fl, cycle);
                goto done;
            }
        }
    }

    fprintf(stderr,
            "flowtest: %u/%u events routed consistently (same port across "
            "cycles)\n", consistent, total);
    for (unsigned fl = 0; fl < NUM_FLOWS; ++fl)
        fprintf(stderr, "  flow %2u → consumer %d (port %d)\n",
                fl, first_map[fl],
                first_map[fl] >= 0 ? consumer_ids[first_map[fl]] : -1);

    printf("result: flows=%u consumers=%u total=%u consistent=%u\n",
           NUM_FLOWS, NUM_CONSUMERS, total, consistent);

done:
    fclose(csv);
    for (unsigned c = 0; c < NUM_CONSUMERS; ++c)
        if (consumers[c]) dlb_detach_port(consumers[c]);
    if (producer) dlb_detach_port(producer);
    if (domain) dlb_detach_sched_domain(domain);
    dlb_reset_sched_domain(dev, domain_id);
    dlb_close(dev);
    return 0;
}

/* ------------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (argc < 4) {
        fprintf(stderr,
            "Usage:\n"
            "  %s victim   DEVICE CPU INFO_FILE STOP_FILE\n"
            "  %s observer DEVICE CPU INFO_FILE STOP_FILE SWEEP_CSV\n"
            "  %s flowtest DEVICE CPU FLOW_CSV\n",
            argv[0], argv[0], argv[0]);
        return 2;
    }

    int device = atoi(argv[2]);
    int cpu = atoi(argv[3]);

    if (cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        sched_setaffinity(0, sizeof(set), &set);
    }

    if (!strcmp(argv[1], "victim") && argc >= 6)
        return run_victim(device, cpu, argv[4], argv[5]);

    if (!strcmp(argv[1], "observer") && argc >= 7)
        return run_observer(device, cpu, argv[4], argv[5], argv[6]);

    if (!strcmp(argv[1], "flowtest") && argc >= 5)
        return run_flowtest(device, cpu, argv[4]);

    fprintf(stderr, "Unknown role or insufficient arguments: %s\n", argv[1]);
    return 2;
}
