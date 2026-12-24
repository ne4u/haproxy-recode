/* Threads that convert images, and a cache of what they made.
 *
 * A conversion takes from milliseconds to seconds: HAProxy's threads must not
 * do it. The workers touch nothing of HAProxy's; a finished job goes to a list
 * of the thread that wants it, which an eventfd wakes.
 *
 * Whoever asks for an image that is being converted, or is about to be, waits for
 * that: a new image on a popular page is wanted by many at once.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <haproxy/api.h>
#include <haproxy/cfgparse.h>
#include <haproxy/errors.h>
#include <haproxy/fd.h>
#include <haproxy/global.h>
#include <haproxy/init.h>
#include <haproxy/stream.h>
#include <haproxy/task.h>
#include <haproxy/tinfo.h>
#include <haproxy/tools.h>
#include <haproxy/xxhash.h>

#include "recode.h"

#define MAX_WORKERS     64
#define BUCKETS         4096
#define RETRY_MS        600000  /* until an image that took too long, or failed, is tried again */

struct entry {
	struct list lru;
	struct entry *next;
	uint64_t key[2];
	struct shared *img;     /* NULL: conversion is not worth it */
	uint64_t until;         /* ms, 0 for ever */
};

/* one conversion; all but <in>, <opts> and <key> under the pool's lock */
struct work {
	struct list list;
	struct list jobs;       /* who waits for it */
	struct shared *in;
	struct webp_opts opts;
	uint64_t key[2];
	int running;
	int keep;               /* goes on even if nobody waits */
	int stop;               /* the worker polls it without the lock */
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t more;
	struct list queue, running;     /* of works */
	struct list done[MAX_THREADS];
	int fd[MAX_THREADS];
	pthread_t threads[MAX_WORKERS];
	int started, stop;
} pool = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.more = PTHREAD_COND_INITIALIZER,
	.queue = LIST_HEAD_INIT(pool.queue),
	.running = LIST_HEAD_INIT(pool.running),
};

static struct {
	pthread_mutex_t lock;
	struct entry *bucket[BUCKETS];
	struct list lru;        /* the most recent first */
	size_t used;
	uint64_t seed;
} cache = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.lru = LIST_HEAD_INIT(cache.lru),
};

static int conf_threads = 2;
static int conf_queue = 64;
static uint conf_cache = 32 * 1024 * 1024;
static uint conf_memory = 256 * 1024 * 1024;
static int held;
static size_t held_bytes;       /* of images that are not in the cache */
static cpu_set_t start_cpus;
static int have_cpus;

/************************** shared images **************************/

struct shared *shared_new(size_t room)
{
	struct shared *i = calloc(1, sizeof(*i));

	if (!i)
		return NULL;
	i->refs = 1;
	if (room) {
		i->b.p = malloc(room);
		if (!i->b.p) {
			free(i);
			return NULL;
		}
		i->b.size = room;
	}
	shared_charge(i);
	return i;
}

struct shared *shared_get(struct shared *i)
{
	HA_ATOMIC_INC(&i->refs);
	return i;
}

void shared_put(struct shared *i)
{
	if (!i || HA_ATOMIC_SUB_FETCH(&i->refs, 1))
		return;
	HA_ATOMIC_SUB(&held_bytes, i->charged);
	rbuf_free(&i->b);
	free(i);
}

void shared_charge(struct shared *i)
{
	const size_t now = sizeof(*i) + i->b.size;

	HA_ATOMIC_ADD(&held_bytes, now - i->charged);
	i->charged = now;
}

/************************** cache **************************/

static uint64_t clock_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static size_t cost(const struct entry *e)
{
	return sizeof(*e) + (e->img ? sizeof(*e->img) + e->img->b.size : 0);
}

static struct entry **find(const uint64_t key[2])
{
	struct entry **e = &cache.bucket[key[0] % BUCKETS];

	while (*e && ((*e)->key[0] != key[0] || (*e)->key[1] != key[1]))
		e = &(*e)->next;
	return e;
}

static void drop(struct entry **at)
{
	struct entry *e = *at;

	if (!e)
		return;
	*at = e->next;
	LIST_DELETE(&e->lru);
	cache.used -= cost(e);
	/* those still sending it hold it from now on */
	if (e->img)
		shared_charge(e->img);
	shared_put(e->img);
	free(e);
}

static int cache_get(const uint64_t key[2], struct shared **out)
{
	struct entry *e;
	int ret = -1;

	pthread_mutex_lock(&cache.lock);
	e = *find(key);
	if (e && (!e->until || clock_ms() < e->until)) {
		LIST_DELETE(&e->lru);
		LIST_INSERT(&cache.lru, &e->lru);
		ret = !!e->img;
		if (ret)
			*out = shared_get(e->img);
	}
	pthread_mutex_unlock(&cache.lock);
	return ret;
}

int pool_cached(const struct rbuf *in, const struct webp_opts *o, uint64_t key[2], struct shared **out)
{
	XXH128_hash_t h;

	/* the seed is secret, so that nobody can prepare two images with the same key */
	h = XXH3_128bits_withSeed(in->p, in->n, XXH3_64bits_withSeed(o, sizeof(*o), cache.seed));
	key[0] = h.low64;
	key[1] = h.high64;
	return cache_get(key, out);
}

/* on a worker thread */
static void cache_put(const uint64_t key[2], enum webp_ret ret, struct shared *img)
{
	struct entry *e, **at;

	if (!conf_cache || (img && img->b.n > conf_cache / 4))
		return;
	e = calloc(1, sizeof(*e));
	if (!e)
		return;
	memcpy(e->key, key, sizeof(e->key));
	if (ret != WEBP_OK && ret != WEBP_SKIP)
		e->until = clock_ms() + RETRY_MS;
	if (img) {
		e->img = shared_get(img);
		HA_ATOMIC_SUB(&held_bytes, e->img->charged);
		e->img->charged = 0;
	}
	pthread_mutex_lock(&cache.lock);
	at = find(e->key);
	if (*at)
		drop(at);
	while (cache.used + cost(e) > conf_cache && !LIST_ISEMPTY(&cache.lru))
		drop(find(LIST_ELEM(cache.lru.p, struct entry *, lru)->key));
	at = &cache.bucket[e->key[0] % BUCKETS];
	e->next = *at;
	*at = e;
	LIST_INSERT(&cache.lru, &e->lru);
	cache.used += cost(e);
	pthread_mutex_unlock(&cache.lock);
}

/************************** workers **************************/

static void free_work(struct work *w)
{
	shared_put(w->in);
	free(w);
}

static enum webp_ret convert(struct work *w, struct shared **out)
{
	enum webp_ret ret;
	int known;

	/* It may have been made since the stream looked: the last one leaves
	 * <running> only once its result is in the cache.
	 */
	known = cache_get(w->key, out);
	if (known >= 0)
		return known ? WEBP_OK : WEBP_SKIP;

	*out = shared_new(0);
	ret = *out ? webp_convert(w->in->b.p, w->in->b.n, &w->opts, &w->stop, &(*out)->b) : WEBP_BAD;
	if (ret == WEBP_OK && (*out)->b.n >= w->in->b.n)
		ret = WEBP_SKIP;
	if (ret == WEBP_OK) {
		rbuf_fit(&(*out)->b);
		shared_charge(*out);
	}
	else {
		shared_put(*out);
		*out = NULL;
	}
	/* Failures and timeouts, too, or each request for such an image keeps a
	 * worker busy for nothing. Only one that was called off says nothing
	 * about the image.
	 */
	if (ret != WEBP_STOPPED || !HA_ATOMIC_LOAD(&w->stop))
		cache_put(w->key, ret, *out);
	return ret;
}

/* <j> has its result; under the lock */
static void hand_over(struct job *j, enum webp_ret ret, struct shared *out)
{
	const uint64_t one = 1;
	const int idle = LIST_ISEMPTY(&pool.done[j->tid]);

	j->w = NULL;
	j->ret = ret;
	j->out = out ? shared_get(out) : NULL;
	LIST_DELETE(&j->list);
	LIST_APPEND(&pool.done[j->tid], &j->list);
	/* otherwise it is awake, and looks until there is nothing left */
	if (idle && write(pool.fd[j->tid], &one, sizeof(one)) < 0) {
		/* full: it is readable, then */
	}
}

static void *worker(void *arg)
{
	struct job *j, *back;
	struct shared *out;
	enum webp_ret ret;
	struct work *w;

	/* traffic comes first; on Linux this is per thread */
	setpriority(PRIO_PROCESS, syscall(SYS_gettid), 10);
	pthread_mutex_lock(&pool.lock);
	while (1) {
		while (LIST_ISEMPTY(&pool.queue) && !pool.stop)
			pthread_cond_wait(&pool.more, &pool.lock);
		if (pool.stop)
			break;
		w = LIST_ELEM(pool.queue.n, struct work *, list);
		LIST_DELETE(&w->list);
		LIST_APPEND(&pool.running, &w->list);
		w->running = 1;
		pthread_mutex_unlock(&pool.lock);

		ret = convert(w, &out);

		pthread_mutex_lock(&pool.lock);
		LIST_DELETE(&w->list);
		pool_leave();   /* first: a client may come back at once */
		list_for_each_entry_safe(j, back, &w->jobs, list)
			hand_over(j, ret, out);
		pthread_mutex_unlock(&pool.lock);
		shared_put(out);
		free_work(w);
		pthread_mutex_lock(&pool.lock);
	}
	pthread_mutex_unlock(&pool.lock);
	return NULL;
}

static void free_job(struct job *j)
{
	shared_put(j->out);
	free(j);
}

/* on the thread that submitted them */
static void on_done(int fd)
{
	struct job *j;
	uint64_t n;

	if (read(fd, &n, sizeof(n)) < 0) {
		/* nothing new */
	}
	fd_cant_recv(fd);
	while (1) {
		pthread_mutex_lock(&pool.lock);
		j = NULL;
		if (!LIST_ISEMPTY(&pool.done[tid])) {
			j = LIST_ELEM(pool.done[tid].n, struct job *, list);
			LIST_DELETE(&j->list);
		}
		pthread_mutex_unlock(&pool.lock);
		if (!j)
			return;
		j->done = 1;
		task_wakeup(j->s->task, TASK_WOKEN_MSG);
	}
}

/* the same image on its way, unless it was called off; under the lock */
static struct work *find_work(const uint64_t key[2])
{
	struct work *w;

	list_for_each_entry(w, &pool.running, list)
		if (w->key[0] == key[0] && w->key[1] == key[1] && !w->stop)
			return w;
	list_for_each_entry(w, &pool.queue, list)
		if (w->key[0] == key[0] && w->key[1] == key[1])
			return w;
	return NULL;
}

struct job *pool_submit(struct stream *s, struct shared **in, const struct webp_opts *o,
                        const uint64_t key[2])
{
	struct job *j = calloc(1, sizeof(*j));
	struct work *w, *new = calloc(1, sizeof(*new));
	struct shared *mine = NULL;

	if (!j || !new) {
		free(j);
		free(new);
		return NULL;
	}
	j->s = s;
	j->tid = tid;
	pthread_mutex_lock(&pool.lock);
	w = find_work(key);
	if (w) {
		/* one copy will do */
		mine = *in;
		*in = shared_get(w->in);
	}
	else {
		w = new;
		new = NULL;
		w->in = shared_get(*in);
		w->opts = *o;
		memcpy(w->key, key, sizeof(w->key));
		LIST_INIT(&w->jobs);
		LIST_APPEND(&pool.queue, &w->list);
		pthread_cond_signal(&pool.more);
	}
	j->w = w;
	LIST_APPEND(&w->jobs, &j->list);
	pthread_mutex_unlock(&pool.lock);
	if (new) {
		free(new);
		shared_put(mine);
		pool_leave();
	}
	return j;
}

/* The stream does not wait any more. <late>: because of the timeout, which counts
 * the time in the queue. A worker that has begun then goes on for as long as the
 * image may take by itself, for the sake of the next request.
 */
void pool_abandon(struct job *j, int late)
{
	struct work *w = NULL;

	if (!j->done) {
		pthread_mutex_lock(&pool.lock);
		w = j->w;
		LIST_DELETE(&j->list);          /* of <w>, or of what is done */
		if (w) {
			w->keep |= late && conf_cache;
			if (!LIST_ISEMPTY(&w->jobs))
				w = NULL;
			else if (w->running) {
				if (!w->keep)
					HA_ATOMIC_STORE(&w->stop, 1);
				w = NULL;
			}
			else
				LIST_DELETE(&w->list);
		}
		pthread_mutex_unlock(&pool.lock);
	}
	if (w) {
		free_work(w);
		pool_leave();
	}
	free_job(j);
}

int pool_enter(void)
{
	if (HA_ATOMIC_LOAD(&held_bytes) >= conf_memory)
		return 0;
	if (_HA_ATOMIC_ADD_FETCH(&held, 1) <= conf_queue)
		return 1;
	_HA_ATOMIC_DEC(&held);
	return 0;
}

void pool_leave(void)
{
	_HA_ATOMIC_DEC(&held);
}

/************************** start and stop **************************/

/* HAProxy binds its threads to CPUs. The workers get those it began with, or
 * they would all share the one of the thread that starts them.
 */
static int before_start(void)
{
	have_cpus = sched_getaffinity(0, sizeof(start_cpus), &start_cpus) == 0;
	cache.seed = ha_random64();
	return ERR_NONE;
}

static int start_workers(void)
{
	pthread_attr_t attr;
	sigset_t all, old;
	int i, ok = 1;

	pthread_attr_init(&attr);
	if (have_cpus)
		pthread_attr_setaffinity_np(&attr, sizeof(start_cpus), &start_cpus);
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	for (i = 0; i < conf_threads && ok; i++) {
		ok = pthread_create(&pool.threads[i], &attr, worker, NULL) == 0;
		pool.started += ok;
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	pthread_attr_destroy(&attr);
	if (!pool.started)
		ha_alert("recode: cannot start threads for WebP.\n");
	return pool.started > 0;
}

static int thread_init(void)
{
	int fd;

	if (!any_webp())
		return 1;
	LIST_INIT(&pool.done[tid]);
	fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (fd < 0 || fd >= global.maxsock) {
		ha_alert("recode: no file descriptor left for WebP.\n");
		if (fd >= 0)
			close(fd);
		return 0;
	}
	pool.fd[tid] = fd;
	fd_insert(fd, &pool, on_done, tgid, ti->ltid_bit);
	fd_want_recv(fd);
	return tid != 0 || start_workers();
}

static void thread_deinit(void)
{
	enc_thread_deinit();
}

static void pool_deinit(void)
{
	struct work *w, *next;
	struct job *j, *back;
	int i;

	pthread_mutex_lock(&pool.lock);
	pool.stop = 1;
	list_for_each_entry(w, &pool.running, list)
		HA_ATOMIC_STORE(&w->stop, 1);
	pthread_cond_broadcast(&pool.more);
	pthread_mutex_unlock(&pool.lock);
	for (i = 0; i < pool.started; i++)
		pthread_join(pool.threads[i], NULL);
	if (pool.started) {
		for (i = 0; i < global.nbthread; i++)
			list_for_each_entry_safe(j, back, &pool.done[i], list)
				free_job(j);
		list_for_each_entry_safe(w, next, &pool.queue, list) {
			list_for_each_entry_safe(j, back, &w->jobs, list)
				free_job(j);
			free_work(w);
		}
	}
	while (!LIST_ISEMPTY(&cache.lru))
		drop(find(LIST_ELEM(cache.lru.n, struct entry *, lru)->key));
}

REGISTER_POST_CHECK(before_start);
REGISTER_PER_THREAD_INIT(thread_init);
REGISTER_PER_THREAD_DEINIT(thread_deinit);
REGISTER_POST_DEINIT(pool_deinit);

/************************** global keywords **************************/

static int parse_global(char **args, int section, struct proxy *curpx, const struct proxy *defpx,
                        const char *file, int line, char **err)
{
	const char *key = args[0] + strlen("tune.recode.webp-");
	char *end;
	long v;

	if (too_many_args(1, args, err, NULL))
		return -1;
	if (strcmp(key, "cache") == 0) {
		if (*args[1] && !parse_size_err(args[1], &conf_cache))
			return 0;
	}
	else if (strcmp(key, "memory") == 0) {
		if (*args[1] && !parse_size_err(args[1], &conf_memory) && conf_memory)
			return 0;
	}
	else {
		v = strtol(args[1], &end, 10);
		if (*args[1] && !*end && v > 0 && v <= (*key == 't' ? MAX_WORKERS : 65536)) {
			*(*key == 't' ? &conf_threads : &conf_queue) = v;
			return 0;
		}
	}
	memprintf(err, "'%s': missing or invalid value '%s'", args[0], args[1]);
	return -1;
}

static struct cfg_kw_list kws = {ILH, {
	{ CFG_GLOBAL, "tune.recode.webp-threads", parse_global },
	{ CFG_GLOBAL, "tune.recode.webp-queue", parse_global },
	{ CFG_GLOBAL, "tune.recode.webp-cache", parse_global },
	{ CFG_GLOBAL, "tune.recode.webp-memory", parse_global },
	{ 0, NULL, NULL }
}};

INITCALL1(STG_REGISTER, cfg_register_keywords, &kws);
