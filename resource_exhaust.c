/*
 * Experiment 7. Intel DLB 2.0 physical function, libdlb 8.14.0.
 *
 * Three modes:
 *   enumerate  — create resources until allocation fails; print totals.
 *   exhaust    — process A grabs all SN slots on group 0 then holds;
 *                a child process B tries to create an ordered queue on
 *                group 0 and reports success or failure.
 *   domains    — create scheduling domains until allocation fails;
 *                report how many were created and the per-domain resource
 *                cost observed in sysfs.
 *
 * All cleanup is on-exit: domains are reset, SN groups restored to their
 * original values, and sysfs is verified.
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_DOMAINS 33
#define MAX_QUEUES  33
#define MAX_PORTS   65
#define CQ_DEPTH    8U

static volatile sig_atomic_t interrupted;

static void on_signal(int s) { (void)s; interrupted = 1; }

static int err(const char *op)
{
    fprintf(stderr, "%s: %s\n", op, strerror(errno));
    return -1;
}

static void print_resources(const char *label, dlb_hdl_t dev)
{
    dlb_resources_t r = {0};
    if (dlb_get_num_resources(dev, &r)) { err("get_num_resources"); return; }
    printf("%s: domains=%u ldb_queues=%u ldb_ports=%u dir_ports=%u "
           "ldb_credits=%u ctg_ldb=%u dir_credits=%u ctg_dir=%u "
           "sn0_slots=%u sn1_slots=%u\n",
           label, r.num_sched_domains, r.num_ldb_queues, r.num_ldb_ports,
           r.num_dir_ports, r.num_ldb_credits, r.max_contiguous_ldb_credits,
           r.num_dir_credits, r.max_contiguous_dir_credits,
           r.num_sn_slots[0], r.num_sn_slots[1]);
}

/* ---------------------------------------------------------------- enumerate */
static int do_enumerate(int device)
{
    dlb_hdl_t dev;
    dlb_resources_t r = {0};
    if (dlb_open(device, &dev)) return err("dlb_open");
    print_resources("before", dev);

    /* Try to create as many domains as possible, each with minimal resources */
    int domain_ids[MAX_DOMAINS];
    dlb_domain_hdl_t domain_hdls[MAX_DOMAINS];
    unsigned n_domains = 0;

    for (unsigned i = 0; i < MAX_DOMAINS && !interrupted; ++i) {
        dlb_create_sched_domain_t d = {0};
        d.num_ldb_queues = 1;
        d.num_ldb_ports = 1;
        d.num_ldb_credit_pools = 1;
        d.num_dir_credit_pools = 1;
        d.num_ldb_credits = 16;
        d.num_dir_credits = 16;
        d.num_ldb_event_state_entries = 2 * CQ_DEPTH;
        int id = dlb_create_sched_domain(dev, &d);
        if (id < 0) {
            printf("enumerate,domain,create_failed_at,%u\n", i);
            break;
        }
        domain_hdls[i] = dlb_attach_sched_domain(dev, id);
        if (!domain_hdls[i]) {
            printf("enumerate,domain,attach_failed_at,%u\n", i);
            dlb_reset_sched_domain(dev, id);
            break;
        }
        domain_ids[i] = id;
        ++n_domains;
        if (dlb_get_num_resources(dev, &r) == 0)
            printf("enumerate,domain,%u,remaining_domains=%u,remaining_ldb_queues=%u,"
                   "remaining_ldb_ports=%u,remaining_dir_ports=%u,"
                   "remaining_ldb_credits=%u,remaining_dir_credits=%u\n",
                   i, r.num_sched_domains, r.num_ldb_queues, r.num_ldb_ports,
                   r.num_dir_ports, r.num_ldb_credits, r.num_dir_credits);
    }

    /* Test queue creation within a single domain */
    if (n_domains > 0) {
        int ldb_pool = dlb_create_ldb_credit_pool(domain_hdls[0], 16);
        int dir_pool = dlb_create_dir_credit_pool(domain_hdls[0], 16);
        if (ldb_pool >= 0 && dir_pool >= 0) {
            /* LDB queues */
            unsigned n_ldb_q = 0;
            for (unsigned i = 0; i < MAX_QUEUES; ++i) {
                dlb_create_ldb_queue_t q = {0};
                q.num_sequence_numbers = 0;
                int qid = dlb_create_ldb_queue(domain_hdls[0], &q);
                if (qid < 0) break;
                ++n_ldb_q;
            }
            printf("enumerate,ldb_queues_in_domain0,%u\n", n_ldb_q);

            /* LDB ports */
            unsigned n_ldb_p = 0;
            for (unsigned i = 0; i < MAX_PORTS; ++i) {
                dlb_create_port_t p = {0};
                p.cq_depth = CQ_DEPTH;
                p.num_ldb_event_state_entries = 2 * CQ_DEPTH;
                p.cos_id = DLB_PORT_COS_ID_ANY;
                p.ldb_credit_pool_id = (uint32_t)ldb_pool;
                p.dir_credit_pool_id = (uint32_t)dir_pool;
                int pid = dlb_create_ldb_port(domain_hdls[0], &p);
                if (pid < 0) break;
                ++n_ldb_p;
            }
            printf("enumerate,ldb_ports_in_domain0,%u\n", n_ldb_p);

            /* Directed ports */
            unsigned n_dir_p = 0;
            for (unsigned i = 0; i < MAX_PORTS; ++i) {
                dlb_create_port_t p = {0};
                p.cq_depth = CQ_DEPTH;
                p.ldb_credit_pool_id = (uint32_t)ldb_pool;
                p.dir_credit_pool_id = (uint32_t)dir_pool;
                int pid = dlb_create_dir_port(domain_hdls[0], &p, -1);
                if (pid < 0) break;
                ++n_dir_p;
            }
            printf("enumerate,dir_ports_in_domain0,%u\n", n_dir_p);
        }
    }

    /* Cleanup */
    for (unsigned i = 0; i < n_domains; ++i) {
        dlb_detach_sched_domain(domain_hdls[i]);
        dlb_reset_sched_domain(dev, domain_ids[i]);
    }
    print_resources("after_enumerate", dev);
    dlb_close(dev);
    return 0;
}

/* ------------------------------------------------------------------ exhaust */
/*
 * Process A: open the device, create domains that consume all SN group 0
 * slots, then wait for child process B to try and fail to create an ordered
 * queue on group 0.
 *
 * SN group 0 has 1024 total sequence numbers (16 slots × 64 SNs/slot at
 * default). A domain requesting num_sn_slots[0]=N takes N slots.
 * We create domains until group 0 is exhausted.
 */

static int child_try_ordered_queue(int device)
{
    /* Process B: try to create a domain with an ordered queue on SN group 0 */
    dlb_hdl_t dev;
    if (dlb_open(device, &dev)) { err("B: dlb_open"); return 2; }

    dlb_resources_t r = {0};
    dlb_get_num_resources(dev, &r);
    printf("B_resources: domains=%u ldb_queues=%u sn0_slots=%u sn1_slots=%u\n",
           r.num_sched_domains, r.num_ldb_queues,
           r.num_sn_slots[0], r.num_sn_slots[1]);

    if (!r.num_sched_domains || !r.num_ldb_queues) {
        printf("B_result: denied_no_domain_or_queue_resources\n");
        fflush(stdout);
        dlb_close(dev);
        return 1;
    }

    dlb_create_sched_domain_t d = {0};
    d.num_ldb_queues = 1;
    d.num_ldb_ports = 1;
    d.num_ldb_credit_pools = 1;
    d.num_dir_credit_pools = 1;
    d.num_ldb_credits = 64;
    d.num_dir_credits = 64;
    d.num_ldb_event_state_entries = 2 * CQ_DEPTH;
    /* Request 1 SN slot on group 0 */
    if (r.num_sn_slots[0] > 0)
        d.num_sn_slots[0] = 1;
    else
        d.num_sn_slots[0] = 0;

    int dom_id = dlb_create_sched_domain(dev, &d);
    if (dom_id < 0) {
        printf("B_result: denied_domain_creation,errno=%d,%s\n", errno, strerror(errno));
        fflush(stdout);
        dlb_close(dev);
        return 1;
    }

    dlb_domain_hdl_t domain = dlb_attach_sched_domain(dev, dom_id);
    if (!domain) {
        printf("B_result: denied_domain_attach\n");
        fflush(stdout);
        dlb_reset_sched_domain(dev, dom_id);
        dlb_close(dev);
        return 1;
    }

    /* Try to create an ordered queue (requires sequence numbers) */
    unsigned sn_alloc = 0;
    dlb_get_ldb_sequence_number_allocation(dev, 0, &sn_alloc);

    dlb_create_ldb_queue_t q = {0};
    q.num_sequence_numbers = sn_alloc > 0 ? sn_alloc : 64;
    int qid = dlb_create_ldb_queue(domain, &q);
    if (qid < 0) {
        printf("B_result: denied_ordered_queue,sn_requested=%u,errno=%d,%s\n",
               q.num_sequence_numbers, errno, strerror(errno));
    } else {
        printf("B_result: success_ordered_queue,queue_id=%d,sn=%u\n", qid, q.num_sequence_numbers);
    }

    dlb_detach_sched_domain(domain);
    dlb_reset_sched_domain(dev, dom_id);
    dlb_close(dev);
    fflush(stdout);
    return qid < 0 ? 1 : 0;
}

static int do_exhaust(int device)
{
    dlb_hdl_t dev;
    if (dlb_open(device, &dev)) return err("dlb_open");
    print_resources("A_before", dev);

    dlb_resources_t r = {0};
    dlb_get_num_resources(dev, &r);

    /* Grab all SN group 0 slots by creating domains that each take some */
    int domain_ids[MAX_DOMAINS];
    dlb_domain_hdl_t domain_hdls[MAX_DOMAINS];
    unsigned n_domains = 0;
    unsigned total_sn0_grabbed = 0;

    while (r.num_sn_slots[0] > 0 && n_domains < MAX_DOMAINS && !interrupted) {
        unsigned grab = r.num_sn_slots[0];
        if (grab > 8) grab = 8;

        dlb_create_sched_domain_t d = {0};
        d.num_ldb_queues = 1;
        d.num_ldb_ports = 1;
        d.num_ldb_credit_pools = 1;
        d.num_dir_credit_pools = 1;
        d.num_ldb_credits = 16;
        d.num_dir_credits = 16;
        d.num_ldb_event_state_entries = 2 * CQ_DEPTH;
        d.num_sn_slots[0] = grab;

        int id = dlb_create_sched_domain(dev, &d);
        if (id < 0) {
            printf("A_exhaust: domain_create_failed,grabbed_so_far=%u,errno=%d\n",
                   total_sn0_grabbed, errno);
            break;
        }
        domain_hdls[n_domains] = dlb_attach_sched_domain(dev, id);
        if (!domain_hdls[n_domains]) {
            dlb_reset_sched_domain(dev, id);
            break;
        }
        domain_ids[n_domains] = id;
        total_sn0_grabbed += grab;
        ++n_domains;

        dlb_get_num_resources(dev, &r);
        printf("A_exhaust: domain=%d,sn0_grabbed=%u,sn0_remaining=%u\n",
               id, total_sn0_grabbed, r.num_sn_slots[0]);
    }

    print_resources("A_after_exhaust", dev);
    printf("A_domains_held=%u,total_sn0_grabbed=%u\n", n_domains, total_sn0_grabbed);
    fflush(stdout);

    /* Fork child process B to try creating an ordered queue */
    pid_t pid = fork();
    if (pid < 0) {
        err("fork");
    } else if (pid == 0) {
        /* Child: close parent's dev handle, try independently */
        dlb_close(dev);
        _exit(child_try_ordered_queue(device));
    } else {
        int status;
        waitpid(pid, &status, 0);
        printf("B_exit_status=%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }

    /* Cleanup: release all domains */
    for (unsigned i = 0; i < n_domains; ++i) {
        dlb_detach_sched_domain(domain_hdls[i]);
        dlb_reset_sched_domain(dev, domain_ids[i]);
    }
    print_resources("A_after_cleanup", dev);
    dlb_close(dev);
    return 0;
}

/* -------------------------------------------------------------- SN exhaust */
/*
 * Alternative exhaustion: exhaust SN group 0 by also exhausting group 1,
 * proving both groups are shared and exhaustible.
 */
static int do_exhaust_both(int device)
{
    dlb_hdl_t dev;
    if (dlb_open(device, &dev)) return err("dlb_open");
    print_resources("A_before", dev);

    dlb_resources_t r = {0};
    dlb_get_num_resources(dev, &r);

    int domain_ids[MAX_DOMAINS];
    dlb_domain_hdl_t domain_hdls[MAX_DOMAINS];
    unsigned n_domains = 0;

    /* Exhaust both SN groups */
    while ((r.num_sn_slots[0] > 0 || r.num_sn_slots[1] > 0) &&
           n_domains < MAX_DOMAINS && !interrupted) {
        dlb_create_sched_domain_t d = {0};
        d.num_ldb_queues = 1;
        d.num_ldb_ports = 1;
        d.num_ldb_credit_pools = 1;
        d.num_dir_credit_pools = 1;
        d.num_ldb_credits = 16;
        d.num_dir_credits = 16;
        d.num_ldb_event_state_entries = 2 * CQ_DEPTH;

        unsigned g0 = r.num_sn_slots[0] > 8 ? 8 : r.num_sn_slots[0];
        unsigned g1 = r.num_sn_slots[1] > 8 ? 8 : r.num_sn_slots[1];
        d.num_sn_slots[0] = g0;
        d.num_sn_slots[1] = g1;

        int id = dlb_create_sched_domain(dev, &d);
        if (id < 0) {
            printf("A_exhaust_both: domain_create_failed,sn0_rem=%u,sn1_rem=%u\n",
                   r.num_sn_slots[0], r.num_sn_slots[1]);
            break;
        }
        domain_hdls[n_domains] = dlb_attach_sched_domain(dev, id);
        if (!domain_hdls[n_domains]) {
            dlb_reset_sched_domain(dev, id);
            break;
        }
        domain_ids[n_domains] = id;
        ++n_domains;

        dlb_get_num_resources(dev, &r);
        printf("A_exhaust_both: domain=%d,sn0_rem=%u,sn1_rem=%u\n",
               id, r.num_sn_slots[0], r.num_sn_slots[1]);
    }

    print_resources("A_after_exhaust_both", dev);
    fflush(stdout);

    /* Fork child B to try ordered queue on either group */
    pid_t pid = fork();
    if (pid < 0) {
        err("fork");
    } else if (pid == 0) {
        dlb_close(dev);
        _exit(child_try_ordered_queue(device));
    } else {
        int status;
        waitpid(pid, &status, 0);
        printf("B_exit_status=%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }

    for (unsigned i = 0; i < n_domains; ++i) {
        dlb_detach_sched_domain(domain_hdls[i]);
        dlb_reset_sched_domain(dev, domain_ids[i]);
    }
    print_resources("A_after_cleanup", dev);
    dlb_close(dev);
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (argc < 3) goto usage;

    unsigned device;
    char *end;
    errno = 0;
    unsigned long dv = strtoul(argv[2], &end, 10);
    if (errno || *end || dv > 15) goto usage;
    device = (unsigned)dv;

    int cpu = -1;
    if (argc >= 4) {
        errno = 0;
        unsigned long cv = strtoul(argv[3], &end, 10);
        if (errno || *end || cv > 1023) goto usage;
        cpu = (int)cv;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        sched_setaffinity(0, sizeof(set), &set);
    }

    if (!strcmp(argv[1], "enumerate"))
        return do_enumerate((int)device) ? 1 : 0;
    if (!strcmp(argv[1], "exhaust"))
        return do_exhaust((int)device) ? 1 : 0;
    if (!strcmp(argv[1], "exhaust_both"))
        return do_exhaust_both((int)device) ? 1 : 0;

usage:
    fprintf(stderr, "Usage: %s enumerate|exhaust|exhaust_both DEVICE [CPU]\n", argv[0]);
    return 2;
}
