/* "http-request serve-precompressed <profile>": answers with a file that was
 * compressed beforehand, <static-root>/<path>.zst or .br, when there is one
 * the client can take. Otherwise the request goes on.
 *
 * The files are read at startup: HAProxy has no access to them later (chroot),
 * and reading would hold up its threads.
 */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <haproxy/action.h>
#include <haproxy/api.h>
#include <haproxy/applet.h>
#include <haproxy/global.h>
#include <haproxy/htx.h>
#include <haproxy/http.h>
#include <haproxy/http_ana.h>
#include <haproxy/http_htx.h>
#include <haproxy/http_rules.h>
#include <haproxy/proxy.h>
#include <haproxy/sc_strm.h>
#include <haproxy/stconn.h>
#include <haproxy/stream.h>
#include <haproxy/tools.h>
#include <import/ebsttree.h>

#include "recode.h"

/* of HAProxy's stream.c, which has it in no header */
enum act_return process_use_service(struct act_rule *rule, struct proxy *px,
                                    struct session *sess, struct stream *s, int flags);

static const char *const suffix[COD_COUNT] = { "", ".zst", ".br" };

static const char *const mime[][2] = {
	{ "html", "text/html" }, { "htm", "text/html" }, { "css", "text/css" },
	{ "js", "text/javascript" }, { "mjs", "text/javascript" },
	{ "json", "application/json" }, { "map", "application/json" },
	{ "webmanifest", "application/manifest+json" },
	{ "xml", "text/xml" }, { "rss", "application/rss+xml" }, { "atom", "application/atom+xml" },
	{ "txt", "text/plain" }, { "md", "text/markdown" }, { "csv", "text/csv" },
	{ "svg", "image/svg+xml" }, { "ico", "image/x-icon" }, { "bmp", "image/bmp" },
	{ "wasm", "application/wasm" }, { "wgsl", "text/wgsl" },
	{ "ttf", "font/ttf" }, { "otf", "font/otf" }, { "eot", "application/vnd.ms-fontobject" },
	{ "pdf", "application/pdf" },
};

/************************** startup **************************/

static const char *mime_type(const struct profile *p, const char *path)
{
	const char *ext = strrchr(path, '.');
	int i;

	if (ext && !strchr(ext, '/')) {
		for (i = p->mime.n - 2; i >= 0; i -= 2)
			if (strcasecmp(ext + 1, p->mime.v[i]) == 0)
				return p->mime.v[i + 1];
		for (i = 0; i < sizeof(mime) / sizeof(*mime); i++)
			if (strcasecmp(ext + 1, mime[i][0]) == 0)
				return mime[i][1];
	}
	return "application/octet-stream";
}

static struct blob *blob_read(const char *path, const struct stat *st, enum coding c)
{
	struct blob *b = calloc(1, sizeof(*b));
	FILE *f = fopen(path, "rb");

	if (b && f && (b->p = malloc(st->st_size + 1))) {
		b->n = st->st_size;
		b->mtime = st->st_mtime;
		snprintf(b->etag, sizeof(b->etag), "\"%llx-%llx-%s\"", (ullong)b->mtime,
		         (ullong)b->n, coding_names[c]);
		/* one byte more than there should be: a file that grows is seen */
		if (fread(b->p, 1, b->n + 1, f) == b->n) {
			fclose(f);
			return b;
		}
	}
	if (f)
		fclose(f);
	if (b)
		free(b->p);
	free(b);
	return NULL;
}

/* <path> begins with the root, whose length is <skip> */
static int add_file(struct profile *p, const char *path, size_t skip, enum coding c,
                    const struct stat *st, uint64_t *total, char **err)
{
	size_t len = strlen(path + skip) - strlen(suffix[c]);
	struct ebmb_node *node;
	struct file *f = calloc(1, sizeof(*f) + len + 1);

	if (!f)
		goto oom;
	memcpy(f->node.key, path + skip, len);
	node = ebst_insert(&p->files, &f->node);
	if (node != &f->node) {
		free(f);
		f = container_of(node, struct file, node);
	}
	f->type = mime_type(p, (const char *)f->node.key);
	*total += st->st_size;
	if (*total > p->files_max) {
		memprintf(err, "the precompressed files in '%s' take more than static-max-size (%u bytes)",
		          p->root, p->files_max);
		return 0;
	}
	f->var[c] = blob_read(path, st, c);
	if (!f->var[c]) {
		memprintf(err, "cannot read '%s'", path);
		return 0;
	}
	return 1;
 oom:
	memprintf(err, "out of memory");
	return 0;
}

static int scan(struct profile *p, const char *dir, size_t skip, uint64_t *total, char **err)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	struct stat st;
	char *path = NULL;
	size_t len, sl;
	int ok = 1, c;

	if (!d) {
		memprintf(err, "cannot open directory '%s'", dir);
		return 0;
	}
	while (ok && (e = readdir(d))) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		memprintf(&path, "%s/%s", dir, e->d_name);
		if (!path || lstat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			ok = scan(p, path, skip, total, err);
			continue;
		}
		/* links to files are followed, those to directories could loop */
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
			continue;
		len = strlen(e->d_name);
		for (c = COD_ZSTD; ok && c < COD_COUNT; c++) {
			sl = strlen(suffix[c]);
			if (p->algo[c].files && len > sl && strcmp(e->d_name + len - sl, suffix[c]) == 0)
				ok = add_file(p, path, skip, c, &st, total, err);
		}
	}
	free(path);
	closedir(d);
	return ok;
}

int files_load(struct profile *p, char **err)
{
	size_t len = strlen(p->root);
	uint64_t total = 0;

	while (len && p->root[len - 1] == '/')
		p->root[--len] = 0;
	return scan(p, len ? p->root : "/.", len ? len : 2, &total, err);
}

void files_free(struct profile *p)
{
	struct ebmb_node *node;
	struct file *f;
	int c;

	while ((node = ebmb_first(&p->files))) {
		f = container_of(node, struct file, node);
		ebmb_delete(node);
		for (c = 0; c < COD_COUNT; c++)
			if (f->var[c]) {
				free(f->var[c]->p);
				free(f->var[c]);
			}
		free(f);
	}
}

/************************** answer **************************/

struct sctx {
	const struct blob *b;
	const char *type;
	enum coding c;
	int vary, head, status;
	size_t pos, end;        /* the part to send */
	int started;
};

static int hex(uint8_t c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* what stands for itself in a path, RFC 3986 */
static int is_plain(int c)
{
	return isalnum(c) || (c && strchr("/-._~!$&'()*+,;=:@", c));
}

/* Each file has one spelling only: escaped is what has to be, in capitals. The
 * rules that guard a path see it as it was sent, so "/%70rivate/" would get past
 * one for "/private/". Whatever comes out is only looked up among the known names.
 */
static const struct file *file_find(struct profile *p, struct ist path)
{
	struct ebmb_node *node;
	size_t i, n = 0;
	int c;

	path = iststop(path, '?');
	if (!path.len || path.len >= trash.size || path.ptr[path.len - 1] == '/')
		return NULL;
	for (i = 0; i < path.len; i++) {
		c = (uint8_t)path.ptr[i];
		if (c == '%') {
			if (path.len - i < 3 || hex(path.ptr[i + 1]) < 0 || hex(path.ptr[i + 2]) < 0)
				return NULL;
			c = hex(path.ptr[i + 1]) << 4 | hex(path.ptr[i + 2]);
			i += 2;
			if (!c || is_plain(c))
				return NULL;
		}
		else if (!is_plain(c))
			return NULL;
		trash.area[n++] = c;
	}
	trash.area[n] = 0;
	node = ebst_lookup(&p->files, trash.area);
	return node ? container_of(node, struct file, node) : NULL;
}

static struct ist header(const struct htx *htx, const char *name)
{
	struct http_hdr_ctx h = { .blk = NULL };

	return http_find_header(htx, ist(name), &h, 1) ? h.value : IST_NULL;
}

static int not_modified(const struct htx *htx, const struct blob *b)
{
	struct http_hdr_ctx h = { .blk = NULL };
	struct ist v;
	struct tm tm;
	int seen = 0;

	while (http_find_header(htx, ist("if-none-match"), &h, 0)) {
		seen = 1;
		v = h.value;
		if (isteq(v, ist("*")))
			return 1;
		if (istmatch(v, ist("W/")))
			v = istadv(v, 2);
		if (isteq(v, ist(b->etag)))
			return 1;
	}
	if (seen)
		return 0;
	v = header(htx, "if-modified-since");
	return isttest(v) && parse_http_date(v.ptr, v.len, &tm) && b->mtime <= my_timegm(&tm);
}

static int number(struct ist *v, uint64_t *n)
{
	size_t digits = 0;

	for (*n = 0; v->len && isdigit((uint8_t)*v->ptr) && digits < 18; *v = istnext(*v), digits++)
		*n = *n * 10 + (*v->ptr - '0');
	return digits > 0;
}

/* One range is honoured; anything else gets the whole file, which is allowed.
 * Returns the status.
 */
static int range(const struct htx *htx, const struct blob *b, size_t *pos, size_t *end)
{
	struct ist v = header(htx, "range"), cond = header(htx, "if-range");
	uint64_t from, to;
	struct tm tm;

	*pos = 0;
	*end = b->n;
	if (!isttest(v) || v.len < 6 || strncasecmp(v.ptr, "bytes=", 6) != 0)
		return 200;
	if (isttest(cond) && !isteq(cond, ist(b->etag)) &&
	    !(parse_http_date(cond.ptr, cond.len, &tm) && b->mtime == my_timegm(&tm)))
		return 200;
	v = istadv(v, 6);
	if (v.len && *v.ptr == '-') {
		v = istnext(v);
		if (!number(&v, &to) || v.len)
			return 200;
		if (!to || !b->n)
			return 416;
		*pos = to < b->n ? b->n - to : 0;
		return 206;
	}
	if (!number(&v, &from) || !v.len || *v.ptr != '-')
		return 200;
	v = istnext(v);
	to = UINT64_MAX;
	if (v.len && (!number(&v, &to) || v.len || to < from))
		return 200;
	if (from >= b->n)
		return 416;
	*pos = from;
	*end = to < b->n ? to + 1 : b->n;
	return 206;
}

static enum act_return serve(struct act_rule *rule, struct proxy *px, struct session *sess,
                             struct stream *s, int flags)
{
	struct profile *p = rule->arg.act.p[0];
	const struct htx *htx = htxbuf(&s->req.buf);
	struct http_hdr_ctx h = { .blk = NULL };
	struct http_uri_parser parser;
	const struct file *f;
	struct sctx *ctx;
	struct accept a;
	enum coding c, best = COD_NONE;
	enum act_return ret;
	int i, q, best_q = 0, vary = 0;

	if (s->txn.http->meth != HTTP_METH_GET && s->txn.http->meth != HTTP_METH_HEAD)
		return ACT_RET_CONT;
	parser = http_uri_parser_init(htx_sl_req_uri(http_get_stline(htx)));
	f = file_find(p, http_parse_path(&parser));
	if (!f)
		return ACT_RET_CONT;

	accept_init(&a);
	while (http_find_header(htx, ist("accept-encoding"), &h, 1))
		accept_encoding(&a, h.value.ptr, h.value.len);
	for (i = 0; (c = p->order[i]); i++) {
		if (!f->var[c])
			continue;
		if (p->algo[c].files == ST_ON)
			vary = 1;
		q = accept_q(&a, c);
		if (!q && p->algo[c].files == ST_ALWAYS)
			q = 1;
		if (q > best_q) {
			best = c;
			best_q = q;
		}
	}
	if (!best) {
		/* what the server sends instead depends on the header too */
		if (vary)
			recode_set_var(s, "txn.recode.vary", "1", 1);
		return ACT_RET_CONT;
	}

	ret = process_use_service(rule, px, sess, s, flags);
	if (ret != ACT_RET_STOP)
		return ret;
	ctx = __sc_appctx(s->scb)->svcctx;
	ctx->b = f->var[best];
	ctx->type = f->type;
	ctx->c = best;
	ctx->vary = vary;
	ctx->head = s->txn.http->meth == HTTP_METH_HEAD;
	ctx->end = ctx->b->n;
	ctx->status = not_modified(htx, ctx->b) ? 304 :
	              ctx->head ? 200 : range(htx, ctx->b, &ctx->pos, &ctx->end);
	return ret;
}

static int applet_start(struct appctx *appctx)
{
	memset(applet_reserve_svcctx(appctx, sizeof(struct sctx)), 0, sizeof(struct sctx));
	return 0;
}

static int send_head(const struct sctx *ctx, struct htx *htx)
{
	const struct blob *b = ctx->b;
	const int body = ctx->status == 200 || ctx->status == 206;
	uint flags = HTX_SL_F_IS_RESP | HTX_SL_F_VER_11 | HTX_SL_F_XFER_LEN;
	char num[24], date[40], rng[72];
	struct htx_sl *sl;
	struct tm tm;
	int ok;

	snprintf(num, sizeof(num), "%zu", body ? ctx->end - ctx->pos : 0);
	if (ctx->status == 416)
		snprintf(rng, sizeof(rng), "bytes */%zu", b->n);
	else
		snprintf(rng, sizeof(rng), "bytes %zu-%zu/%zu", ctx->pos, ctx->end - 1, b->n);
	get_gmtime(b->mtime, &tm);
	strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tm);

	if (ctx->status != 304)
		flags |= HTX_SL_F_CLEN;
	if (!body || ctx->head || ctx->pos == ctx->end)
		flags |= HTX_SL_F_BODYLESS;
	sl = htx_add_stline(htx, HTX_BLK_RES_SL, flags, ist("HTTP/1.1"), ist(ultoa(ctx->status)),
	                    ist(http_get_reason(ctx->status)));
	if (!sl)
		return 0;
	sl->info.res.status = ctx->status;
	ok = ctx->status == 304 || htx_add_header(htx, ist("content-length"), ist(num));
	if (body)
		ok = ok && htx_add_header(htx, ist("content-type"), ist(ctx->type)) &&
		     htx_add_header(htx, ist("content-encoding"), ist(coding_names[ctx->c])) &&
		     htx_add_header(htx, ist("accept-ranges"), ist("bytes"));
	if (ctx->status != 416)
		ok = ok && htx_add_header(htx, ist("etag"), ist(b->etag)) &&
		     htx_add_header(htx, ist("last-modified"), ist(date));
	if (ctx->status == 206 || ctx->status == 416)
		ok = ok && htx_add_header(htx, ist("content-range"), ist(rng));
	if (ctx->vary)
		ok = ok && htx_add_header(htx, ist("vary"), ist("Accept-Encoding"));
	return ok && htx_add_endof(htx, HTX_BLK_EOH);
}

static void applet_io(struct appctx *appctx)
{
	struct sctx *ctx = appctx->svcctx;
	struct buffer *out;
	struct htx *htx;
	size_t room;

	if (applet_fl_test(appctx, APPCTX_FL_EOS | APPCTX_FL_ERROR))
		goto end;
	out = applet_get_outbuf(appctx);
	if (!out) {
		applet_have_more_data(appctx);
		goto end;
	}
	htx = htx_from_buf(out);
	if (!ctx->started) {
		if (!applet_get_inbuf(appctx) || !applet_htx_input_data(appctx)) {
			applet_need_more_data(appctx);
			htx_to_buf(htx, out);
			goto end;
		}
		if (!send_head(ctx, htx)) {
			htx_reset(htx);
			htx_to_buf(htx, out);
			applet_set_eos(appctx);
			applet_set_error(appctx);
			goto end;
		}
		ctx->started = 1;
		if (ctx->head || (ctx->status != 200 && ctx->status != 206))
			ctx->pos = ctx->end;
	}
	if (ctx->pos < ctx->end) {
		room = applet_htx_output_room(appctx);
		if (room)
			ctx->pos += htx_add_data(htx, ist2(ctx->b->p + ctx->pos, MIN(room, ctx->end - ctx->pos)));
	}
	if (ctx->pos < ctx->end || !htx_set_eom(htx))
		applet_have_more_data(appctx);
	else {
		applet_set_eoi(appctx);
		applet_set_eos(appctx);
	}
	htx_to_buf(htx, out);
 end:
	applet_reset_input(appctx);
}

static const struct applet serve_applet = {
	.obj_type = OBJ_TYPE_APPLET,
	.flags = APPLET_FL_NEW_API | APPLET_FL_HTX,
	.name = "<RECODE>",
	.init = applet_start,
	.fct = applet_io,
	.rcv_buf = appctx_htx_rcv_buf,
	.snd_buf = appctx_htx_snd_buf,
};

/************************** configuration **************************/

static int serve_check(struct act_rule *rule, struct proxy *px, char **err)
{
	char *name = rule->arg.act.p[1];
	struct profile *p = profile_find(name, strlen(name));

	if (!p) {
		memprintf(err, "serve-precompressed: no recode-profile named '%s'", name);
		return 0;
	}
	if (!p->algo[COD_ZSTD].files && !p->algo[COD_BR].files) {
		memprintf(err, "serve-precompressed: recode-profile '%s' has neither 'zstd-static' nor 'brotli-static'", name);
		return 0;
	}
	rule->arg.act.p[0] = p;
	return 1;
}

static void serve_release(struct act_rule *rule)
{
	ha_free(&rule->arg.act.p[1]);
}

static enum act_parse_ret serve_parse(const char **args, int *cur_arg, struct proxy *px,
                                      struct act_rule *rule, char **err)
{
	if (!*args[*cur_arg]) {
		memprintf(err, "expects the name of a recode-profile");
		return ACT_RET_PRS_ERR;
	}
	rule->arg.act.p[1] = strdup(args[(*cur_arg)++]);
	if (!rule->arg.act.p[1]) {
		memprintf(err, "out of memory");
		return ACT_RET_PRS_ERR;
	}
	rule->action = ACT_CUSTOM;
	rule->action_ptr = serve;
	rule->check_ptr = serve_check;
	rule->release_ptr = serve_release;
	rule->applet = serve_applet;
	return ACT_RET_PRS_OK;
}

static struct action_kw_list actions = { ILH, {
	{ "serve-precompressed", serve_parse },
	{ /* END */ }
}};

INITCALL1(STG_REGISTER, http_req_keywords_register, &actions);
