/* "recode-profile" sections */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <brotli/encode.h>
#include <zstd.h>

#include <haproxy/cfgparse.h>
#include <haproxy/errors.h>
#include <haproxy/global.h>
#include <haproxy/init.h>
#include <haproxy/tools.h>

#include "recode.h"

const char *const coding_names[COD_COUNT] = { "identity", "zstd", "br" };

static struct list profiles = LIST_HEAD_INIT(profiles);
static struct profile *cur;

struct profile *profile_find(const char *name, size_t len)
{
	struct profile *p;

	list_for_each_entry(p, &profiles, list)
		if (strlen(p->name) == len && memcmp(p->name, name, len) == 0)
			return p;
	return NULL;
}

int any_webp(void)
{
	struct profile *p;

	list_for_each_entry(p, &profiles, list)
		if (p->webp)
			return 1;
	return 0;
}

/* the media type alone is compared, without its parameters */
int type_match(const struct strs *types, struct ist value)
{
	int i;

	value = iststop(value, ';');
	while (value.len && (value.ptr[value.len - 1] == ' ' || value.ptr[value.len - 1] == '\t'))
		value.len--;
	for (i = 0; i < types->n; i++) {
		if (isteqi(value, ist(types->v[i])))
			return 1;
		/* gRPC compresses its messages itself and breaks otherwise */
		if (strcmp(types->v[i], "*") == 0 && value.len &&
		    !(value.len >= 16 && strncasecmp(value.ptr, "application/grpc", 16) == 0))
			return 1;
	}
	return 0;
}

static int strs_add(struct strs *l, const char *s)
{
	char **v = realloc(l->v, (l->n + 1) * sizeof(*v));

	if (!v)
		return 0;
	l->v = v;
	v[l->n] = strdup(s);
	return v[l->n] ? ++l->n : 0;
}

static void strs_free(struct strs *l)
{
	while (l->n)
		free(l->v[--l->n]);
	ha_free(&l->v);
}

static int parse_int(const char *s, long min, long max, long *out)
{
	char *end;

	*out = strtol(s, &end, 10);
	return *s && !*end && *out >= min && *out <= max;
}

static int parse_flag(const char *s, int *out)
{
	*out = strcmp(s, "on") == 0;
	return *out || strcmp(s, "off") == 0;
}

/* text/html always is one of the types */
static int set_types(struct strs *l, char **args)
{
	strs_free(l);
	if (!strs_add(l, "text/html"))
		return 0;
	for (; **args; args++)
		if (!strs_add(l, *args))
			return 0;
	return 1;
}

static struct profile *profile_new(const char *name, const char *file, int line)
{
	struct profile *p = calloc(1, sizeof(*p));

	if (!p)
		return NULL;
	p->name = strdup(name);
	p->conf_file = strdup(file);
	p->conf_line = line;
	p->order[0] = COD_ZSTD;
	p->order[1] = COD_BR;
	p->algo[COD_ZSTD].level = 1;
	p->algo[COD_BR].level = 6;
	p->algo[COD_ZSTD].min = p->algo[COD_BR].min = 20;
	p->lgwin = 19;
	p->webp_opts.quality = 80;
	p->webp_opts.method = 4;
	p->webp_opts.gif = 1;
	p->webp_opts.max_pixels = 16000000;
	p->webp_opts.gif_pixels = 32000000;
	p->webp_min = 1024;
	p->webp_max = 10 * 1024 * 1024;
	p->webp_opts.timeout = 5000;
	p->files = EB_ROOT_UNIQUE;     /* .zst and .br share an entry */
	p->files_max = 256 * 1024 * 1024;
	if (!p->name || !p->conf_file || !strs_add(&p->algo[COD_BR].types, "text/html") ||
	    !strs_add(&p->algo[COD_ZSTD].types, "text/html") ||
	    !strs_add(&p->algo[COD_ZSTD].types, "application/wasm") ||
	    !strs_add(&p->algo[COD_ZSTD].types, "text/wgsl"))
		return NULL;    /* the process is about to stop */
	return p;
}

/* zstd-* and brotli-*, <key> without that prefix; -1: no such keyword, 0: bad value */
static int algo_keyword(struct profile *p, enum coding c, const char *key, char **args)
{
	struct algo_conf *a = &p->algo[c];
	long v;

	if (strcmp(key, "comp-level") == 0) {
		if (c == COD_ZSTD ? !parse_int(args[1], ZSTD_minCLevel(), ZSTD_maxCLevel(), &v) || !v
		                  : !parse_int(args[1], BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY, &v))
			return 0;
		a->level = v;
		return 1;
	}
	if (strcmp(key, "min-length") == 0)
		return !parse_size_err(args[1], &a->min);
	if (strcmp(key, "types") == 0)
		return *args[1] && set_types(&a->types, args + 1);
	if (strcmp(key, "static") == 0) {
		if (strcmp(args[1], "always") == 0) {
			a->files = ST_ALWAYS;
			return 1;
		}
		return parse_flag(args[1], &a->files);
	}
	return -1;
}

static int keyword(struct profile *p, char **args)
{
	const char *key = args[0], *val = args[1];
	uint size;
	long v;
	int i;

	if (strcmp(key, "zstd") == 0)
		return parse_flag(val, &p->algo[COD_ZSTD].on);
	if (strcmp(key, "brotli") == 0)
		return parse_flag(val, &p->algo[COD_BR].on);
	if (strcmp(key, "webp") == 0)
		return parse_flag(val, &p->webp);
	if (strcmp(key, "offload") == 0)
		return parse_flag(val, &p->offload);
	if (strcmp(key, "types") == 0)
		return *val && set_types(&p->algo[COD_ZSTD].types, args + 1) &&
		       set_types(&p->algo[COD_BR].types, args + 1);
	if (strcmp(key, "prefer") == 0) {
		if (strcmp(val, "zstd") != 0 && strcmp(val, "brotli") != 0)
			return 0;
		p->order[0] = *val == 'z' ? COD_ZSTD : COD_BR;
		p->order[1] = *val == 'z' ? COD_BR : COD_ZSTD;
		return 1;
	}
	if (strcmp(key, "zstd-dict-file") == 0) {
		free(p->dict_file);
		return *val && (p->dict_file = strdup(val));
	}
	if (strncmp(key, "zstd-", 5) == 0)
		return algo_keyword(p, COD_ZSTD, key + 5, args);
	if (strcmp(key, "brotli-window") == 0) {
		if (parse_size_err(val, &size))
			return 0;
		for (i = BROTLI_MIN_WINDOW_BITS; i <= BROTLI_MAX_WINDOW_BITS; i++)
			if (size == 1U << i) {
				p->lgwin = i;
				return 1;
			}
		return 0;
	}
	if (strncmp(key, "brotli-", 7) == 0)
		return algo_keyword(p, COD_BR, key + 7, args);

	if (strcmp(key, "webp-quality") == 0) {
		if (!parse_int(val, 0, 100, &v))
			return 0;
		p->webp_opts.quality = v;
		return 1;
	}
	if (strcmp(key, "webp-method") == 0) {
		if (!parse_int(val, 0, 6, &v))
			return 0;
		p->webp_opts.method = v;
		return 1;
	}
	if (strcmp(key, "webp-png-lossless") == 0)
		return parse_flag(val, &p->webp_opts.png_lossless);
	if (strcmp(key, "webp-gif") == 0)
		return parse_flag(val, &p->webp_opts.gif);
	if (strcmp(key, "webp-gif-max-pixels") == 0) {
		if (!parse_int(val, 1, 2147483647, &v))
			return 0;
		p->webp_opts.gif_pixels = v;
		return 1;
	}
	if (strcmp(key, "webp-min-length") == 0)
		return !parse_size_err(val, &p->webp_min);
	if (strcmp(key, "webp-max-length") == 0)
		return !parse_size_err(val, &p->webp_max) && p->webp_max;
	if (strcmp(key, "webp-max-pixels") == 0) {
		if (!parse_int(val, 1, 268435456, &v))
			return 0;
		p->webp_opts.max_pixels = v;
		return 1;
	}
	if (strcmp(key, "webp-timeout") == 0)
		return !parse_time_err(val, &p->webp_opts.timeout, TIME_UNIT_MS) && p->webp_opts.timeout;

	if (strcmp(key, "static-root") == 0) {
		free(p->root);
		return *val && (p->root = strdup(val));
	}
	if (strcmp(key, "static-max-size") == 0)
		return !parse_size_err(val, &p->files_max);
	if (strcmp(key, "static-type") == 0)
		return *val && *args[2] && strs_add(&p->mime, val) && strs_add(&p->mime, args[2]);
	return -1;
}

static int takes_many(const char *key)
{
	return strcmp(key, "types") == 0 || strcmp(key, "zstd-types") == 0 ||
	       strcmp(key, "brotli-types") == 0;
}

static int parse_section(const char *file, int line, char **args, int kwm)
{
	int ret;

	if (strcmp(args[0], "recode-profile") == 0) {
		if (!*args[1] || *args[2] || strcmp(args[1], "off") == 0) {
			ha_alert("parsing [%s:%d]: '%s' expects one name, other than 'off'.\n", file, line, args[0]);
			return ERR_ALERT | ERR_FATAL;
		}
		if (profile_find(args[1], strlen(args[1]))) {
			ha_alert("parsing [%s:%d]: recode-profile '%s' exists already.\n", file, line, args[1]);
			return ERR_ALERT | ERR_FATAL;
		}
		cur = profile_new(args[1], file, line);
		if (!cur) {
			ha_alert("parsing [%s:%d]: out of memory.\n", file, line);
			return ERR_ALERT | ERR_ABORT;
		}
		LIST_APPEND(&profiles, &cur->list);
		return 0;
	}
	if (!cur)
		return ERR_ALERT | ERR_FATAL;
	ret = keyword(cur, args);
	if (ret < 0)
		ha_alert("parsing [%s:%d]: unknown keyword '%s' in a recode-profile.\n", file, line, args[0]);
	else if (!ret)
		ha_alert("parsing [%s:%d]: '%s': missing or invalid value '%s'.\n", file, line, args[0], args[1]);
	else if (!takes_many(args[0]) && *args[strcmp(args[0], "static-type") == 0 ? 3 : 2]) {
		ha_alert("parsing [%s:%d]: '%s': too many values.\n", file, line, args[0]);
		ret = 0;
	}
	return ret > 0 ? 0 : ERR_ALERT | ERR_FATAL;
}

static int load_dict(struct profile *p, char **err)
{
	FILE *f = fopen(p->dict_file, "rb");
	struct stat st;
	char *buf = NULL;
	int ok = 0;

	if (!f || fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || !st.st_size) {
		memprintf(err, "cannot read zstd-dict-file '%s'", p->dict_file);
		goto end;
	}
	buf = malloc(st.st_size);
	if (buf && fread(buf, 1, st.st_size, f) == st.st_size) {
		p->dict = ZSTD_createCDict(buf, st.st_size, p->algo[COD_ZSTD].level);
		ok = !!p->dict;
	}
	if (!ok)
		memprintf(err, "cannot use zstd-dict-file '%s'", p->dict_file);
 end:
	if (f)
		fclose(f);
	free(buf);
	return ok;
}

/* all sections are known: read what they refer to, while files can be reached */
static int post_parse(void)
{
	struct profile *p;
	char *err = NULL;
	int ret = 0;

	list_for_each_entry(p, &profiles, list) {
		const struct algo_conf *z = &p->algo[COD_ZSTD], *b = &p->algo[COD_BR];

		if (p->dict_file && z->level > 19) {
			ha_alert("recode-profile '%s' [%s:%d]: a dictionary needs a zstd-comp-level of 19 or less.\n",
			         p->name, p->conf_file, p->conf_line);
			ret |= ERR_ALERT | ERR_FATAL;
			continue;
		}
		if ((z->on && z->level > 15) || (b->on && b->level > 9))
			ha_warning("recode-profile '%s' [%s:%d]: a zstd-comp-level above 15 or a brotli-comp-level "
			           "above 9 holds up all traffic of a thread for up to hundreds of milliseconds at a time; "
			           "keep these for precompressed files.\n", p->name, p->conf_file, p->conf_line);
		if ((z->files || b->files) && !p->root) {
			memprintf(&err, "'zstd-static' and 'brotli-static' need a 'static-root'");
			goto bad;
		}
		if (p->dict_file && !load_dict(p, &err))
			goto bad;
		if (p->root && (z->files || b->files) && !files_load(p, &err))
			goto bad;
		continue;
 bad:
		ha_alert("recode-profile '%s' [%s:%d]: %s.\n", p->name, p->conf_file, p->conf_line, err);
		ha_free(&err);
		ret |= ERR_ALERT | ERR_FATAL;
	}
	return ret;
}

static void profiles_deinit(void)
{
	struct profile *p, *back;
	int c;

	list_for_each_entry_safe(p, back, &profiles, list) {
		LIST_DELETE(&p->list);
		for (c = 0; c < COD_COUNT; c++)
			strs_free(&p->algo[c].types);
		strs_free(&p->mime);
		ZSTD_freeCDict(p->dict);
		files_free(p);
		free(p->root);
		free(p->dict_file);
		free(p->conf_file);
		free(p->name);
		free(p);
	}
}

REGISTER_CONFIG_SECTION("recode-profile", parse_section, NULL);
REGISTER_CONFIG_POSTPARSER("recode-profile", post_parse);
REGISTER_POST_DEINIT(profiles_deinit);
REGISTER_BUILD_OPTS("Built with the recode filter (zstd, brotli, WebP)");
