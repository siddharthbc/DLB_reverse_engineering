/*
 * lb_bench.c - compare Intel DLB hardware load balancing with software balancers.
 *
 * One producer thread hands numbered work items to `workers` worker threads, each
 * pinned to its own core, which perform a fixed synthetic amount of work per item.
 * The ONLY thing that differs between modes is how items reach the workers:
 *
 *   dlb     the producer enqueues to a DLB load-balanced (unordered) queue and the
 *           device hands each item to a free worker port (hardware dispatch)
 *   mutex   one shared software queue behind a mutex; workers pop from it (a pull
 *           model that also self-balances, but contends on the lock)
 *   rr      one software queue per worker; the producer assigns item i to worker
 *           i mod N (static round-robin, no shared lock, but no load balancing)
 *
 * We measure dispatch latency (producer enqueue -> worker picks the item up), the
 * metric a load balancer is responsible for, and the throughput achieved. Comparing
 * dlb vs mutex isolates the cost of software dispatch and lock contention; comparing
 * {dlb, mutex} vs rr under worker imbalance isolates dynamic load balancing.
 *
 * Everything is this process's own synthetic work. Separate program so the other
 * benchmarks and their checksums stay unchanged.
 */
#define _GNU_SOURCE
#include <dlb.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if !defined(__linux__)
#error "lb_bench requires Linux and a matching Intel libdlb SDK"
#endif

#define TAG 0xd1b0U
#define MAX_WORKERS 24U

enum mode { MODE_DLB, MODE_MUTEX, MODE_RR };

struct options {
    enum mode mode;
    int device;
    unsigned workers, events, trials;
    unsigned rate_keps;   /* target thousands of events/sec, 0 = open loop */
    unsigned work_ns;     /* synthetic service time per item */
    unsigned slow_mult;   /* worker 0's service multiplier (imbalance); 1 = balanced */
    unsigned credits;
    unsigned block, position;
    int cpus[MAX_WORKERS + 1];
    unsigned ncpus;
    const char *csv;
};

/* ------------------------------------------------------------- DLB backend */
struct dlb_ctx {
    dlb_hdl_t dev;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t tx, worker[MAX_WORKERS];
    int domain_id, queue, tx_id, worker_id[MAX_WORKERS];
    unsigned credits, workers;
    bool combined;
    atomic_int alert;
};

/* ------------------------------------------------------- software queue(s) */
struct swq {
    int64_t *buf;
    unsigned cap, head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t cond;
};

struct shared {
    enum mode mode;
    unsigned events, work_ns, slow_mult, workers;
    int producer_cpu;
    uint64_t *send_ts, *recv_ts;
    uint64_t interval_ns;            /* 0 = open loop */
    uint64_t t_start;
    atomic_int done;                 /* producer finished enqueuing (software modes) */
    atomic_uint completed;           /* items fully processed (DLB termination) */
    struct dlb_ctx *d;
    struct swq *shared_q;            /* MODE_MUTEX */
    struct swq *rr_q;                /* MODE_RR: array[workers] */
    pthread_barrier_t barrier;
};

struct worker_arg { struct shared *s; unsigned idx; int cpu; };

static volatile int interrupted;

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts)) { perror("clock_gettime"); exit(EXIT_FAILURE); }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int api_error(const char *op) { fprintf(stderr, "%s: %s\n", op, strerror(errno)); return -1; }

static int numeric(const char *s, unsigned max, unsigned *value)
{
    char *end; unsigned long n;
    if (!s || s[0] < '0' || s[0] > '9') return -1;
    errno = 0; n = strtoul(s, &end, 10);
    if (errno || *end || n > max) return -1;
    *value = (unsigned)n; return 0;
}

static void pin_self(int cpu)
{
    cpu_set_t set;
    if (cpu < 0) return;
    CPU_ZERO(&set); CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set))
        fprintf(stderr, "warning: could not pin to CPU %d: %s\n", cpu, strerror(errno));
}

static void spin_ns(uint64_t ns)
{
    uint64_t end = now_ns() + ns;
    while (now_ns() < end) { /* busy service time */ }
}

/* ------------------------------------------------------- software queue ops */
static int swq_init(struct swq *q, unsigned cap)
{
    q->buf = malloc((size_t)cap * sizeof(*q->buf));
    if (!q->buf) return -1;
    q->cap = cap; q->head = q->tail = q->count = 0;
    if (pthread_mutex_init(&q->lock, NULL) || pthread_cond_init(&q->cond, NULL)) return -1;
    return 0;
}

static void swq_reset(struct swq *q) { q->head = q->tail = q->count = 0; }

static void swq_push(struct swq *q, int64_t v)
{
    pthread_mutex_lock(&q->lock);
    q->buf[q->tail] = v;
    q->tail = (q->tail + 1) % q->cap;
    ++q->count;
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->lock);
}

/* Returns an id, or -1 when the queue is empty and the producer is done. */
static int64_t swq_pop(struct swq *q, atomic_int *done)
{
    int64_t v;
    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !atomic_load(done))
        pthread_cond_wait(&q->cond, &q->lock);
    if (q->count == 0) { pthread_mutex_unlock(&q->lock); return -1; }
    v = q->buf[q->head];
    q->head = (q->head + 1) % q->cap;
    --q->count;
    pthread_mutex_unlock(&q->lock);
    return v;
}

/* --------------------------------------------------------------- DLB setup */
static void on_alert(dlb_alert_t *alert, int domain_id, void *arg)
{
    struct dlb_ctx *d = arg; (void)domain_id;
    if (alert->id != DLB_ALERT_DOMAIN_RESET) atomic_store(&d->alert, (int)alert->id + 1);
}

static int dlb_setup(struct dlb_ctx *d, const struct options *o)
{
    dlb_dev_cap_t cap = {0};
    dlb_resources_t r = {0};
    dlb_create_sched_domain_t sd = {0};
    dlb_create_ldb_queue_t q = {0};
    dlb_create_port_t p = {0};
    unsigned i, ports = o->workers + 1;
    int pool, dir_pool = -1;

    memset(d, 0, sizeof(*d));
    atomic_init(&d->alert, 0);
    d->domain_id = d->queue = d->tx_id = -1;
    for (i = 0; i < MAX_WORKERS; ++i) d->worker_id[i] = -1;
    d->workers = o->workers;
    d->credits = o->credits;

    if (dlb_open(o->device, &d->dev)) return api_error("dlb_open");
    if (dlb_get_dev_capabilities(d->dev, &cap)) return api_error("dlb_get_dev_capabilities");
    if (dlb_get_num_resources(d->dev, &r)) return api_error("dlb_get_num_resources");
    d->combined = cap.combined_credits;
    if (!r.num_sched_domains || !r.num_ldb_queues || r.num_ldb_ports < ports) {
        fprintf(stderr, "Insufficient domain/queue/port resources\n"); return -1;
    }
    if (d->combined) {
        if (!r.num_credit_pools || r.num_credits < d->credits) { fprintf(stderr, "credits\n"); return -1; }
        sd.num_credit_pools = 1; sd.num_credits = d->credits;
    } else {
        if (!r.num_ldb_credit_pools || !r.num_dir_credit_pools ||
            r.max_contiguous_ldb_credits < d->credits || r.max_contiguous_dir_credits < 64) {
            fprintf(stderr, "credit pools/credits\n"); return -1;
        }
        sd.num_ldb_credit_pools = sd.num_dir_credit_pools = 1;
        sd.num_ldb_credits = d->credits; sd.num_dir_credits = 64;
    }
    sd.num_ldb_queues = 1;
    sd.num_ldb_ports = ports;
    sd.num_ldb_event_state_entries = ports * 16U;
    d->domain_id = dlb_create_sched_domain(d->dev, &sd);
    if (d->domain_id < 0) return api_error("dlb_create_sched_domain");
    d->domain = dlb_attach_sched_domain(d->dev, d->domain_id);
    if (!d->domain) return api_error("dlb_attach_sched_domain");
    pool = d->combined ? dlb_create_credit_pool(d->domain, (int)d->credits)
                       : dlb_create_ldb_credit_pool(d->domain, (int)d->credits);
    if (pool < 0) return api_error("create credit pool");
    if (!d->combined) {
        dir_pool = dlb_create_dir_credit_pool(d->domain, 64);
        if (dir_pool < 0) return api_error("dlb_create_dir_credit_pool");
    }
    q.num_sequence_numbers = 0;             /* unordered: hardware load balances */
    d->queue = dlb_create_ldb_queue(d->domain, &q);
    if (d->queue < 0) return api_error("create queue");

    p.cq_depth = 8;
    p.num_ldb_event_state_entries = 16;
    p.cos_id = DLB_PORT_COS_ID_ANY;
    if (d->combined) p.credit_pool_id = (uint32_t)pool;
    else { p.ldb_credit_pool_id = (uint32_t)pool; p.dir_credit_pool_id = (uint32_t)dir_pool; }

    d->tx_id = dlb_create_ldb_port(d->domain, &p);
    if (d->tx_id < 0) return api_error("create producer port");
    d->tx = dlb_attach_ldb_port(d->domain, d->tx_id);
    if (!d->tx) return api_error("attach producer port");
    for (i = 0; i < o->workers; ++i) {
        d->worker_id[i] = dlb_create_ldb_port(d->domain, &p);
        if (d->worker_id[i] < 0) return api_error("create worker port");
        d->worker[i] = dlb_attach_ldb_port(d->domain, d->worker_id[i]);
        if (!d->worker[i]) return api_error("attach worker port");
        if (dlb_link_queue(d->worker[i], d->queue, 0)) return api_error("link queue");
    }
    if (dlb_launch_domain_alert_thread(d->domain, on_alert, d))
        return api_error("dlb_launch_domain_alert_thread");
    if (dlb_start_sched_domain(d->domain)) return api_error("dlb_start_sched_domain");
    return 0;
}

static int dlb_teardown(struct dlb_ctx *d)
{
    unsigned i; int failed = 0;
    for (i = 0; i < d->workers; ++i)
        if (d->worker[i] && dlb_detach_port(d->worker[i])) failed = api_error("detach worker");
    if (d->tx && dlb_detach_port(d->tx)) failed = api_error("detach producer");
    if (d->domain && dlb_detach_sched_domain(d->domain)) failed = api_error("detach domain");
    if (d->domain_id >= 0 && d->dev && dlb_reset_sched_domain(d->dev, d->domain_id))
        failed = api_error("reset domain");
    if (d->dev && dlb_close(d->dev)) failed = api_error("dlb_close");
    return failed;
}

/* ----------------------------------------------------------- threads */
static void dispatch(struct shared *s, unsigned i)
{
    if (s->mode == MODE_DLB) {
        dlb_event_t e;
        memset(&e, 0, sizeof(e));
        e.send.udata64 = i;
        e.send.udata16 = TAG;
        e.send.queue_id = (uint8_t)s->d->queue;
        e.send.sched_type = SCHED_UNORDERED;
        for (;;) {
            int n = dlb_send(s->d->tx, 1, &e);
            if (n == 1) return;
            if (n < 0) { api_error("dlb_send"); interrupted = 1; return; }
            if (atomic_load(&s->d->alert)) { interrupted = 1; return; }
        }
    } else if (s->mode == MODE_MUTEX) {
        swq_push(s->shared_q, (int64_t)i);
    } else {
        swq_push(&s->rr_q[i % s->workers], (int64_t)i);
    }
}

static void *producer_thread(void *arg)
{
    struct shared *s = arg;
    unsigned i;
    pin_self(s->producer_cpu);
    pthread_barrier_wait(&s->barrier);
    s->t_start = now_ns();
    for (i = 0; i < s->events && !interrupted; ++i) {
        if (s->interval_ns) {
            uint64_t target = s->t_start + (uint64_t)i * s->interval_ns;
            while (now_ns() < target) { /* pace to target rate */ }
        }
        s->send_ts[i] = now_ns();
        dispatch(s, i);
    }
    atomic_store(&s->done, 1);
    if (s->mode == MODE_MUTEX) {
        pthread_mutex_lock(&s->shared_q->lock);
        pthread_cond_broadcast(&s->shared_q->cond);
        pthread_mutex_unlock(&s->shared_q->lock);
    } else if (s->mode == MODE_RR) {
        for (i = 0; i < s->workers; ++i) {
            pthread_mutex_lock(&s->rr_q[i].lock);
            pthread_cond_broadcast(&s->rr_q[i].cond);
            pthread_mutex_unlock(&s->rr_q[i].lock);
        }
    }
    return NULL;
}

static void *worker_thread(void *arg)
{
    struct worker_arg *wa = arg;
    struct shared *s = wa->s;
    unsigned idx = wa->idx;
    unsigned mult = (idx == 0) ? s->slow_mult : 1U;
    pin_self(wa->cpu);
    pthread_barrier_wait(&s->barrier);

    if (s->mode == MODE_DLB) {
        /* The producer's "done" flag cannot end a DLB worker: a send is not yet in
         * any completion queue, so the queue can look empty with items still in
         * flight. Stop only when every item has been processed globally. */
        uint64_t deadline = now_ns() + UINT64_C(60000000000);
        for (;;) {
            dlb_event_t e;
            int n = dlb_recv(s->d->worker[idx], 1, false, &e);
            if (n < 0) { api_error("dlb_recv"); interrupted = 1; break; }
            if (n == 1) {
                int64_t id = (int64_t)e.recv.udata64;
                s->recv_ts[id] = now_ns();
                if (s->work_ns) spin_ns((uint64_t)s->work_ns * mult);
                if (dlb_release(s->d->worker[idx], 1) != 1) { api_error("dlb_release"); interrupted = 1; break; }
                atomic_fetch_add(&s->completed, 1);
                continue;
            }
            if (atomic_load(&s->completed) >= s->events) break;
            if (interrupted || atomic_load(&s->d->alert)) { interrupted = 1; break; }
            if (now_ns() > deadline) { fprintf(stderr, "worker %u stalled\n", idx); interrupted = 1; break; }
        }
    } else {
        /* Software pushes are synchronous: once "done" is set every item is already
         * in the ring, so draining to empty-and-done processes them all. */
        for (;;) {
            int64_t id = (s->mode == MODE_MUTEX) ? swq_pop(s->shared_q, &s->done)
                                                 : swq_pop(&s->rr_q[idx], &s->done);
            if (id < 0 || interrupted) break;
            s->recv_ts[id] = now_ns();
            if (s->work_ns) spin_ns((uint64_t)s->work_ns * mult);
            atomic_fetch_add(&s->completed, 1);
        }
    }
    return NULL;
}

/* ----------------------------------------------------------- one trial */
static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static uint32_t pct(const uint32_t *s, unsigned n, double p)
{
    return n ? s[(unsigned)(p * (n - 1) + 0.5)] : 0;
}

static int run_trial(struct shared *s, const struct options *o, unsigned trial, FILE *csv)
{
    pthread_t prod, workers[MAX_WORKERS];
    struct worker_arg wargs[MAX_WORKERS];
    uint32_t *lat;
    unsigned i, n = 0;
    uint64_t sum = 0, makespan;
    double eps;

    memset(s->send_ts, 0, (size_t)s->events * sizeof(*s->send_ts));
    memset(s->recv_ts, 0, (size_t)s->events * sizeof(*s->recv_ts));
    atomic_store(&s->done, 0);
    atomic_store(&s->completed, 0);
    if (s->mode == MODE_MUTEX) swq_reset(s->shared_q);
    else if (s->mode == MODE_RR) for (i = 0; i < s->workers; ++i) swq_reset(&s->rr_q[i]);
    if (pthread_barrier_init(&s->barrier, NULL, s->workers + 1)) return api_error("barrier");

    for (i = 0; i < s->workers; ++i) {
        wargs[i].s = s; wargs[i].idx = i;
        wargs[i].cpu = o->cpus[(i + 1) % o->ncpus];
        if (pthread_create(&workers[i], NULL, worker_thread, &wargs[i])) return api_error("pthread_create worker");
    }
    if (pthread_create(&prod, NULL, producer_thread, s)) return api_error("pthread_create producer");
    pthread_join(prod, NULL);
    for (i = 0; i < s->workers; ++i) pthread_join(workers[i], NULL);
    pthread_barrier_destroy(&s->barrier);
    if (interrupted) { fprintf(stderr, "interrupted\n"); return -1; }

    lat = malloc((size_t)s->events * sizeof(*lat));
    if (!lat) return api_error("malloc lat");
    makespan = 0;
    for (i = 0; i < s->events; ++i) {
        if (!s->recv_ts[i] || s->recv_ts[i] < s->send_ts[i]) continue;   /* unprocessed/bad */
        lat[n++] = (uint32_t)(s->recv_ts[i] - s->send_ts[i]);
        sum += lat[n - 1];
        if (s->recv_ts[i] - s->t_start > makespan) makespan = s->recv_ts[i] - s->t_start;
    }
    if (n != s->events) {
        fprintf(stderr, "trial %u: only %u of %u items completed\n", trial, n, s->events);
        free(lat); return -1;
    }
    qsort(lat, n, sizeof(*lat), cmp_u32);
    eps = makespan ? (double)n * 1e9 / (double)makespan : 0.0;
    if (fprintf(csv, "%u,%u,%s,%u,%u,%u,%u,%u,%.0f,%.0f,%u,%u,%u,%u,%u\n",
                o->block, o->position, o->mode == MODE_DLB ? "dlb" : o->mode == MODE_MUTEX ? "mutex" : "rr",
                s->workers, o->rate_keps, s->work_ns, s->slow_mult, trial,
                eps, (double)sum / n, pct(lat, n, 0.5), pct(lat, n, 0.9), pct(lat, n, 0.99),
                pct(lat, n, 0.999), lat[n - 1]) < 0) { free(lat); return api_error("write csv"); }
    free(lat);
    return 0;
}

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
        "Usage: %s --mode dlb|mutex|rr --cpus c0,c1,... --csv FILE [options]\n"
        "  --mode M          dlb (hardware), mutex (shared locked queue), rr (static round-robin)\n"
        "  --cpus LIST       comma CPUs: first = producer, rest = workers (>= workers+1)\n"
        "  --csv FILE        append per-trial rows (created with header if new)\n"
        "  --device N        /dev/dlbN for mode dlb [0]\n"
        "  --workers N       worker threads, 1..%u [8]\n"
        "  --events N        items per trial [100000]\n"
        "  --trials N        trials [10]\n"
        "  --rate-keps N     target thousands of events/sec, 0 = open loop [0]\n"
        "  --work-ns N       synthetic service time per item [2000]\n"
        "  --slow-mult N     worker 0 service multiplier (imbalance), 1 = balanced [1]\n"
        "  --credits N       DLB domain credits [1024]\n"
        "  --block N --position N   labels copied into the CSV [0]\n",
        prog, MAX_WORKERS);
}

static int parse(int argc, char **argv, struct options *o)
{
    static const struct option opts[] = {
        {"mode", required_argument, NULL, 'm'}, {"cpus", required_argument, NULL, 'C'},
        {"csv", required_argument, NULL, 'o'}, {"device", required_argument, NULL, 'd'},
        {"workers", required_argument, NULL, 'w'}, {"events", required_argument, NULL, 'e'},
        {"trials", required_argument, NULL, 'n'}, {"rate-keps", required_argument, NULL, 'r'},
        {"work-ns", required_argument, NULL, 'k'}, {"slow-mult", required_argument, NULL, 's'},
        {"credits", required_argument, NULL, 'c'}, {"block", required_argument, NULL, 'b'},
        {"position", required_argument, NULL, 'p'}, {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int c; unsigned n; bool mode_given = false;
    *o = (struct options){.device = 0, .workers = 8, .events = 100000, .trials = 10,
                          .rate_keps = 0, .work_ns = 2000, .slow_mult = 1, .credits = 1024};
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case 'm':
            if (!strcmp(optarg, "dlb")) o->mode = MODE_DLB;
            else if (!strcmp(optarg, "mutex")) o->mode = MODE_MUTEX;
            else if (!strcmp(optarg, "rr")) o->mode = MODE_RR;
            else return -1;
            mode_given = true; break;
        case 'C': {
            char *copy = strdup(optarg), *tok, *save = NULL;
            if (!copy) return -1;
            o->ncpus = 0;
            for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                if (o->ncpus > MAX_WORKERS || numeric(tok, CPU_SETSIZE - 1, &n)) { free(copy); return -1; }
                o->cpus[o->ncpus++] = (int)n;
            }
            free(copy); break;
        }
        case 'o': o->csv = optarg; break;
        case 'd': if (numeric(optarg, INT_MAX, &n)) return -1; o->device = (int)n; break;
        case 'w': if (numeric(optarg, MAX_WORKERS, &o->workers) || !o->workers) return -1; break;
        case 'e': if (numeric(optarg, 10000000, &o->events) || o->events < 100) return -1; break;
        case 'n': if (numeric(optarg, 1000, &o->trials) || !o->trials) return -1; break;
        case 'r': if (numeric(optarg, 100000, &o->rate_keps)) return -1; break;
        case 'k': if (numeric(optarg, 10000000, &o->work_ns)) return -1; break;
        case 's': if (numeric(optarg, 1000, &o->slow_mult) || !o->slow_mult) return -1; break;
        case 'c': if (numeric(optarg, 8192, &o->credits) || !o->credits) return -1; break;
        case 'b': if (numeric(optarg, 1000000, &o->block)) return -1; break;
        case 'p': if (numeric(optarg, 1000000, &o->position)) return -1; break;
        case 'h': usage(stdout, argv[0]); return 1;
        default: return -1;
        }
    }
    if (optind != argc || !mode_given || !o->csv || !*o->csv) return -1;
    if (o->ncpus < o->workers + 1) {
        fprintf(stderr, "need at least workers+1 = %u CPUs in --cpus\n", o->workers + 1); return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct options o;
    struct shared s;
    struct dlb_ctx d;
    struct swq shared_q, rr_q[MAX_WORKERS];
    FILE *csv;
    unsigned t, i, made_rr = 0;
    int p = parse(argc, argv, &o), result = EXIT_SUCCESS;
    bool have_dlb = false;

    if (p > 0) return EXIT_SUCCESS;
    if (p < 0) { usage(stderr, argv[0]); return 2; }

    memset(&s, 0, sizeof(s));
    s.mode = o.mode; s.events = o.events; s.work_ns = o.work_ns;
    s.slow_mult = o.slow_mult; s.workers = o.workers; s.producer_cpu = o.cpus[0];
    s.interval_ns = o.rate_keps ? (UINT64_C(1000000) / o.rate_keps) : 0;
    s.send_ts = malloc((size_t)o.events * sizeof(*s.send_ts));
    s.recv_ts = malloc((size_t)o.events * sizeof(*s.recv_ts));
    if (!s.send_ts || !s.recv_ts) { perror("malloc"); return EXIT_FAILURE; }

    if (o.mode == MODE_DLB) {
        if (dlb_setup(&d, &o)) { result = EXIT_FAILURE; goto done; }
        have_dlb = true; s.d = &d;
    } else if (o.mode == MODE_MUTEX) {
        if (swq_init(&shared_q, o.events + o.workers + 16)) { perror("swq"); result = EXIT_FAILURE; goto done; }
        s.shared_q = &shared_q;
    } else {
        unsigned capper = o.events / o.workers + 64;
        for (i = 0; i < o.workers; ++i) {
            if (swq_init(&rr_q[i], capper)) { perror("swq"); result = EXIT_FAILURE; goto done; }
            ++made_rr;
        }
        s.rr_q = rr_q;
    }

    csv = fopen(o.csv, "a");
    if (!csv) { api_error("open csv"); result = EXIT_FAILURE; goto done; }
    if (fseek(csv, 0, SEEK_END) == 0 && ftell(csv) == 0)
        fprintf(csv, "block,position,mode,workers,rate_keps,work_ns,slow_mult,trial,"
                     "achieved_eps,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns\n");
    for (t = 0; t < o.trials && !interrupted; ++t)
        if (run_trial(&s, &o, t, csv)) { result = EXIT_FAILURE; break; }
    if (fclose(csv)) result = EXIT_FAILURE;

    fprintf(stderr, "%s: workers=%u rate_keps=%u work_ns=%u slow_mult=%u trials=%u%s\n",
            o.mode == MODE_DLB ? "dlb" : o.mode == MODE_MUTEX ? "mutex" : "rr",
            o.workers, o.rate_keps, o.work_ns, o.slow_mult, o.trials,
            result == EXIT_SUCCESS ? " ok" : " FAILED");
done:
    if (have_dlb && dlb_teardown(&d)) result = EXIT_FAILURE;
    if (o.mode == MODE_MUTEX && s.shared_q) free(shared_q.buf);
    for (i = 0; i < made_rr; ++i) free(rr_q[i].buf);
    free(s.send_ts); free(s.recv_ts);
    return result;
}
