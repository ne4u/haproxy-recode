#ifndef RECODE_H
#define RECODE_H

#include <haproxy/api.h>
#include <haproxy/applet-t.h>
#include <haproxy/proxy-t.h>
#include <haproxy/stream-t.h>
#include <import/ebmbtree.h>
#include <import/ist.h>

#include "codec.h"

enum { ST_OFF = 0, ST_ON, ST_ALWAYS };

struct strs {
	char **v;
	int n;
};

struct algo_conf {
	int on;
	int level;
	uint min;               /* smallest Content-Length to compress */
	struct strs types;
	int files;              /* ST_*: precompressed files */
};

/* a precompressed file, held in memory */
struct blob {
	uint8_t *p;
	size_t n;
	time_t mtime;
	char etag[48];
};

struct file {
	struct blob *var[COD_COUNT];
	const char *type;
	struct ebmb_node node;  /* key: the path in the URL; must be last */
};

/* a "recode-profile" section */
struct profile {
	struct list list;
	char *name;
	char *conf_file;
	int conf_line;

	struct algo_conf algo[COD_COUNT];
	enum coding order[COD_COUNT];   /* preference, ended by COD_NONE */
	int lgwin;
	char *dict_file;
	struct ZSTD_CDict_s *dict;
	int offload;

	int webp;
	struct webp_opts webp_opts;
	uint webp_min, webp_max;

	char *root;
	struct strs mime;               /* extension, type, extension, ... */
	struct eb_root files;
	uint files_max;                 /* bytes */
};

extern const char *const coding_names[COD_COUNT];

/* config.c */
struct profile *profile_find(const char *name, size_t len);
int type_match(const struct strs *types, struct ist value);
int any_webp(void);

/* static.c */
int files_load(struct profile *p, char **err);
void files_free(struct profile *p);

/* filter.c */
void recode_set_var(struct stream *s, const char *name, const char *val, size_t len);

/* pool.c */

/* an image that several hold: streams, a worker, the cache */
struct shared {
	int refs;
	size_t charged;         /* what of it counts for webp-memory */
	struct rbuf b;          /* only read once there is a second holder */
};

struct shared *shared_new(size_t room);
struct shared *shared_get(struct shared *i);
void shared_put(struct shared *i);
void shared_charge(struct shared *i);   /* after it has grown */

struct work;

/* a stream that waits for a conversion, which others may wait for as well */
struct job {
	struct list list;
	struct work *w;         /* under the pool's lock; NULL: it has ended */
	struct shared *out;
	struct stream *s;
	int tid;
	int done;               /* the owning thread's: <out> and <ret> are there */
	enum webp_ret ret;
};

int pool_enter(void);           /* takes one of the places for images in work */
void pool_leave(void);
/* 1: <out> has the result, 0: known not to be worth it, -1: not known */
int pool_cached(const struct rbuf *in, const struct webp_opts *o, uint64_t key[2], struct shared **out);
/* Takes over the caller's place, unless it fails. <in> may become the same image
 * as another stream holds it.
 */
struct job *pool_submit(struct stream *s, struct shared **in, const struct webp_opts *o, const uint64_t key[2]);
void pool_abandon(struct job *j, int late);

#endif
