/* "filter recode <profile>": compresses responses with zstd or brotli and
 * converts JPEG, PNG and GIF images to WebP, whichever the client can take.
 *
 * Every byte of a body that passes is taken out of the channel, goes through
 * the encoder (or, for images, through a store and a worker thread) and what
 * comes of it is put back as far as it fits. So no size depends on that of
 * HAProxy's buffers.
 */
#include <string.h>

#include <haproxy/api.h>
#include <haproxy/cfgparse.h>
#include <haproxy/channel.h>
#include <haproxy/compression.h>
#include <haproxy/counters.h>
#include <haproxy/dynbuf.h>
#include <haproxy/errors.h>
#include <haproxy/filters.h>
#include <haproxy/global.h>
#include <haproxy/http.h>
#include <haproxy/http_ana.h>
#include <haproxy/http_htx.h>
#include <haproxy/htx.h>
#include <haproxy/log.h>
#include <haproxy/proxy.h>
#include <haproxy/sample.h>
#include <haproxy/sc_strm.h>
#include <haproxy/stconn.h>
#include <haproxy/stream.h>
#include <haproxy/tools.h>
#include <haproxy/vars.h>

#include "recode.h"

#define MIN_ROOM 256            /* in the buffer, for more of an image to come in */

extern uint compress_min_idle;

static const char *recode_id = "recode filter";

struct conf {
	char *name;
	struct profile *p;
};

enum state {
	S_IDLE = 0,
	S_COLLECT,      /* taking in an image, the headers wait */
	S_CONVERT,      /* a worker has it */
	S_RUN,          /* the body passes through us */
	S_DONE,
};

struct ctx {
	enum state state;
	struct accept ae;
	int webp_ok;
	int theirs;             /* HAProxy's own compression has this response */
	const struct profile *p;

	enum coding coding;     /* COD_NONE: the body stays as it is */
	struct enc *enc;
	int flush;              /* send what there is after each piece */
	struct shared *first;   /* to be sent ahead of <out>, or NULL */
	struct rbuf out;        /* to be sent */
	size_t pos;             /* how much of <first>, or else of <out>, was */
	int eom;                /* the end of the message was seen, and taken off */
	int ended;              /* the encoder got its last byte */
	int is_webp;
	uint64_t in_bytes, out_bytes;

	int entered;            /* see pool_enter(); until there is a job */
	struct job *job;
	uint64_t key[2];
	struct shared *orig;    /* the image, until it is sent or replaced */
};

/************************** helpers **************************/

void recode_set_var(struct stream *s, const char *name, const char *val, size_t len)
{
	struct sample smp;

	memset(&smp, 0, sizeof(smp));
	smp_set_owner(&smp, s->be, s->sess, s, SMP_OPT_FINAL);
	smp.flags = SMP_F_CONST;
	smp.data.type = SMP_T_STR;
	smp.data.u.str = b_make((char *)val, len, 0, len);
	vars_set_by_name(name, strlen(name), &smp);
}

static struct ist get_var(struct stream *s, const char *name)
{
	struct sample smp;

	memset(&smp, 0, sizeof(smp));
	smp_set_owner(&smp, s->be, s->sess, s, SMP_OPT_FINAL);
	if (!vars_get_by_name(name, strlen(name), &smp, NULL) || smp.data.type != SMP_T_STR)
		return IST_NULL;
	return ist2(b_orig(&smp.data.u.str), b_data(&smp.data.u.str));
}

static struct ist get_header(const struct htx *htx, const char *name)
{
	struct http_hdr_ctx h = { .blk = NULL };

	return http_find_header(htx, ist(name), &h, 1) ? h.value : IST_NULL;
}

static void del_header(struct htx *htx, const char *name)
{
	struct http_hdr_ctx h = { .blk = NULL };

	while (http_find_header(htx, ist(name), &h, 1))
		http_remove_header(htx, &h);
}

static int has_token(const struct htx *htx, const char *name, const char *token)
{
	struct http_hdr_ctx h = { .blk = NULL };

	while (http_find_header(htx, ist(name), &h, 0))
		if (isteqi(h.value, ist(token)))
			return 1;
	return 0;
}

static int add_vary(struct htx *htx, const char *field)
{
	return has_token(htx, "vary", field) || has_token(htx, "vary", "*") ||
	       http_add_header(htx, ist("vary"), ist(field), 0);
}

/* The headers that hold for the original bytes only. The ETag can stay as a
 * weak one, so that the client can still revalidate.
 */
static void new_bytes(struct htx *htx)
{
	static const char *const drop[] = {
		"accept-ranges", "content-md5", "digest", "content-digest", "repr-digest",
	};
	struct http_hdr_ctx h = { .blk = NULL };
	struct ist v = ist2(trash.area, 0);
	int i;

	for (i = 0; i < sizeof(drop) / sizeof(*drop); i++)
		del_header(htx, drop[i]);
	if (http_find_header(htx, ist("etag"), &h, 1) && h.value.len && *h.value.ptr == '"') {
		if (istcat(&v, ist("W/"), trash.size) < 0 || istcat(&v, h.value, trash.size) < 0 ||
		    !http_replace_header_value(htx, &h, v, 0))
			del_header(htx, "etag");
	}
}

/************************** what to do with a response **************************/

/* "txn.recode.profile" replaces the filter's profile, "off" turns it off */
static const struct profile *pick_profile(struct stream *s, struct filter *f)
{
	const struct conf *conf = FLT_CONF(f);
	struct ist name = get_var(s, "txn.recode.profile");
	const struct profile *p;

	if (!istlen(name))
		return conf->p;
	if (isteq(name, ist("off")))
		return NULL;
	p = profile_find(name.ptr, name.len);
	if (!p)
		send_log(strm_fe(s), LOG_WARNING, "recode: no profile '%.*s', using '%s'\n",
		         (int)name.len, name.ptr, conf->name);
	return p ? p : conf->p;
}

/* common to both kinds */
static int may_change(const struct stream *s, const struct http_msg *msg, const struct htx *htx)
{
	const struct ist etag = get_header(htx, "etag");

	return s->txn.http->meth != HTTP_METH_HEAD && s->txn.http->meth != HTTP_METH_CONNECT &&
	       (msg->flags & HTTP_MSGF_XFER_LEN) && !(msg->flags & HTTP_MSGF_BODYLESS) &&
	       !isttest(get_header(htx, "content-encoding")) &&
	       !has_token(htx, "cache-control", "no-transform") &&
	       (!isttest(etag) || http_get_etag_type(etag) != ETAG_INVALID);
}

static int64_t declared_length(const struct htx *htx)
{
	const struct ist v = get_header(htx, "content-length");
	long long n;

	if (!isttest(v) || strl2llrc(v.ptr, v.len, &n) != 0 || n < 0)
		return -1;
	return n;
}

/* the coding to use; <vary> tells whether another client could get another */
static enum coding pick_coding(const struct ctx *ctx, const struct stream *s,
                               const struct http_msg *msg, const struct htx *htx, int *vary)
{
	const struct profile *p = ctx->p;
	const int st = s->txn.http->status;
	const struct ist type = get_header(htx, "content-type");
	const int64_t len = declared_length(htx);
	enum coding c, best = COD_NONE;
	int i, q, best_q = 0;

	*vary = 0;
	if (st < 200 || st == 204 || st == 205 || st == 206 || (st > 299 && st != 403 && st != 404))
		return COD_NONE;
	if (!istlen(type) || !may_change(s, msg, htx))
		return COD_NONE;
	for (i = 0; (c = p->order[i]); i++) {
		const struct algo_conf *a = &p->algo[c];

		if (!a->on || (len >= 0 && len < a->min) || !type_match(&a->types, type))
			continue;
		*vary = 1;
		q = accept_q(&ctx->ae, c);
		if (q > best_q) {
			best = c;
			best_q = q;
		}
	}
	/* chunked encoding needs HTTP/1.1 */
	if (!(msg->flags & HTTP_MSGF_VER_11) || !(s->txn.http->req.flags & HTTP_MSGF_VER_11))
		return COD_NONE;
	/* "maxcompcpuusage" */
	return th_ctx->idle_pct < compress_min_idle ? COD_NONE : best;
}

static int is_image(const struct profile *p, const struct stream *s, const struct http_msg *msg, const struct htx *htx)
{
	static char *types[] = { "image/jpeg", "image/png", "image/jpg", "image/gif" };
	const struct strs list = { types, p->webp_opts.gif ? 4 : 3 };
	const struct ist type = get_header(htx, "content-type");

	return s->txn.http->meth == HTTP_METH_GET && s->txn.http->status == 200 &&
	       istlen(type) && type_match(&list, type) && may_change(s, msg, htx);
}

/************************** the body **************************/

static void ctx_clear(struct ctx *ctx)
{
	if (ctx->job)
		pool_abandon(ctx->job, 0);
	ctx->job = NULL;
	if (ctx->entered)
		pool_leave();
	ctx->entered = 0;
	enc_free(ctx->enc);
	ctx->enc = NULL;
	rbuf_free(&ctx->out);
	shared_put(ctx->first);
	shared_put(ctx->orig);
	ctx->first = ctx->orig = NULL;
}

/* for the logs and the statistics */
static void finish(struct ctx *ctx, struct stream *s)
{
	const char *name = ctx->is_webp ? "webp" : coding_names[ctx->coding];
	const uint64_t in = ctx->in_bytes, out = ctx->out_bytes;
	const int changed = ctx->is_webp || ctx->coding;
	char num[48];

	ctx->state = S_DONE;
	ctx_clear(ctx);
	if (!changed)
		return;
	recode_set_var(s, "txn.recode.algo", name, strlen(name));
	recode_set_var(s, "txn.recode.in", num, snprintf(num, sizeof(num), "%llu", (ullong)in));
	recode_set_var(s, "txn.recode.out", num, snprintf(num, sizeof(num), "%llu", (ullong)out));
	if (out)
		recode_set_var(s, "txn.recode.ratio", num,
		               snprintf(num, sizeof(num), "%llu.%03llu", (ullong)(in / out),
		                        (ullong)(in % out * 1000 / out)));
	if (s->sess->fe_tgcounters) {
		_HA_ATOMIC_ADD(&s->sess->fe_tgcounters->comp_in[COMP_DIR_RES], in);
		_HA_ATOMIC_ADD(&s->sess->fe_tgcounters->comp_out[COMP_DIR_RES], out);
		_HA_ATOMIC_INC(&s->sess->fe_tgcounters->p.http.comp_rsp);
	}
	if (s->be_tgcounters && (s->flags & SF_BE_ASSIGNED)) {
		_HA_ATOMIC_ADD(&s->be_tgcounters->comp_in[COMP_DIR_RES], in);
		_HA_ATOMIC_ADD(&s->be_tgcounters->comp_out[COMP_DIR_RES], out);
		_HA_ATOMIC_INC(&s->be_tgcounters->p.http.comp_rsp);
	}
}

static int encode(struct ctx *ctx, struct ist v, enum enc_op op)
{
	const size_t before = ctx->out.n;
	int ok;

	ok = ctx->enc ? enc_run(ctx->enc, v.ptr, v.len, op, &ctx->out)
	              : rbuf_put(&ctx->out, v.ptr, v.len);
	ctx->in_bytes += v.len;
	ctx->out_bytes += ctx->out.n - before;
	return ok;
}

/* Takes the <len> bytes at <offset> out of <htx> and encodes them. Returns how
 * many are left there, which are trailers, or -1.
 */
static ssize_t take(struct ctx *ctx, struct htx *htx, uint offset, uint len)
{
	struct htx_ret at = htx_find_offset(htx, offset);
	struct htx_blk *blk = at.blk;
	uint32_t skip = at.ret, n;
	int data = 0, last;
	struct ist v;

	while (blk && len) {
		if (htx_get_blk_type(blk) == HTX_BLK_NOOP) {
			if (blk->flags & HTX_BLK_FL_EOM)
				ctx->eom = 1;
			len -= MIN(len, htx_get_blksz(blk) - skip);
			blk = htx_remove_blk(htx, blk);
			skip = 0;
			continue;
		}
		if (htx_get_blk_type(blk) != HTX_BLK_DATA)
			break;
		v = istadv(htx_get_blk_value(htx, blk), skip);
		n = MIN(v.len, len);
		last = n == v.len;
		v.len = n;
		if (!encode(ctx, v, ENC_MORE))
			return -1;
		data = 1;
		len -= n;
		if (last && (blk->flags & HTX_BLK_FL_EOM)) {
			ctx->eom = 1;
			blk->flags &= ~HTX_BLK_FL_EOM;
		}
		if (last && !skip)
			blk = htx_remove_blk(htx, blk);
		else {
			/* a part that has passed, or that is not ours yet, stays */
			blk = htx_replace_blk_value(htx, blk, v, ist2(v.ptr, 0));
			if (!blk)
				return -1;
			if (!last)
				break;
			blk = htx_get_next_blk(htx, blk);
		}
		skip = 0;
	}
	if (!ctx->ended && (ctx->eom || len)) {
		ctx->ended = 1;
		if (!encode(ctx, IST_NULL, ENC_END))
			return -1;
	}
	else if (data && ctx->flush && !encode(ctx, IST_NULL, ENC_FLUSH))
		return -1;
	return len;
}

/* puts <v> into <htx> at <offset>, ahead of what is there */
static int put_at(struct htx *htx, uint offset, struct ist v)
{
	struct htx_ret at = htx_find_offset(htx, offset);

	if (at.blk && htx_get_blk_type(at.blk) == HTX_BLK_DATA)
		return !!htx_replace_blk_value(htx, at.blk,
		                               ist2(htx_get_blk_ptr(htx, at.blk) + at.ret, 0), v);
	return !!htx_add_last_data(htx, v);
}

/* moves on what fits of <b>, and <offset> with it; 1 once all of it is gone */
static int send_some(struct ctx *ctx, struct htx *htx, uint *offset, const struct rbuf *b)
{
	/* what follows us may want to add something, as the headers' rules do */
	const int room = (int)htx_free_data_space(htx) - global.tune.maxrewrite;
	size_t n = b->n - ctx->pos;

	if (n && room > 0) {
		n = MIN(n, (size_t)room);
		if (put_at(htx, *offset, ist2(b->p + ctx->pos, n))) {
			ctx->pos += n;
			*offset += n;
		}
	}
	if (ctx->pos < b->n)
		return 0;
	ctx->pos = 0;
	return 1;
}

static int recode_payload(struct stream *s, struct filter *f, struct http_msg *msg,
                          unsigned int offset, unsigned int len)
{
	struct ctx *ctx = f->ctx;
	struct channel *chn = msg->chn;
	struct htx_blk *tail;
	struct htx *htx;
	uint32_t before;
	ssize_t left;
	int diff;

	if (!(chn->flags & CF_ISRESP) || ctx->state != S_RUN)
		return len;
	if (!b_size(&chn->buf) && !b_alloc(&chn->buf, DB_CHANNEL)) {
		chn->analyse_exp = tick_add(now_ms, 10);
		return 0;
	}
	/* one that is still to come may be another filter's, as bwlim's */
	if (tick_is_expired(chn->analyse_exp, now_ms))
		chn->analyse_exp = TICK_ETERNITY;
	htx = htx_from_buf(&chn->buf);
	before = htx->data;

	/* the end alone may have come, onto a block that has passed */
	tail = htx_get_tail_blk(htx);
	if (offset == htx->data && tail && (tail->flags & HTX_BLK_FL_EOM)) {
		tail->flags &= ~HTX_BLK_FL_EOM;
		ctx->eom = 1;
	}
	left = take(ctx, htx, offset, len);
	if (left < 0)
		return -1;

	if (ctx->first && send_some(ctx, htx, &offset, &ctx->first->b)) {
		shared_put(ctx->first);
		ctx->first = NULL;
	}
	if (!ctx->first && send_some(ctx, htx, &offset, &ctx->out)) {
		ctx->out.n = 0;
		sc_have_room(chn_prod(chn));
		if (ctx->ended && (!ctx->eom || htx_set_eom(htx))) {
			left = 0;
			finish(ctx, s);
		}
	}
	else {
		/* until the client took some, nothing more may come in */
		channel_dont_read(chn);
	}
	if (ctx->state == S_RUN && (ctx->first || ctx->out.n || ctx->ended))
		chn->flags |= CF_WAKE_WRITE;

	diff = (int)(htx->data - before);
	htx_to_buf(htx, &chn->buf);
	if (diff)
		flt_update_offsets(f, chn, diff);
	return (int)len + diff - (int)left;
}

/* the server's close may end the message while a part of it is still here */
static int recode_end(struct stream *s, struct filter *f, struct http_msg *msg)
{
	struct ctx *ctx = f->ctx;

	if (!(msg->chn->flags & CF_ISRESP) || ctx->state != S_RUN)
		return 1;
	msg->msg_state = HTTP_MSG_DATA;
	msg->chn->flags |= CF_WAKE_WRITE;
	return 0;
}

static void run(struct ctx *ctx, struct stream *s, struct filter *f, struct channel *chn)
{
	ctx->state = S_RUN;
	/* others can work on theirs now, however slowly this client reads */
	if (ctx->entered)
		pool_leave();
	ctx->entered = 0;
	chn_prod(chn)->flags |= SC_FL_NO_FASTFWD;
	chn->analyse_exp = TICK_ETERNITY;
	register_data_filter(s, chn, f);
	chn->flags |= CF_WAKE_ONCE;
}

/************************** compression **************************/

static void start_encoder(struct ctx *ctx, struct stream *s, struct filter *f,
                          struct http_msg *msg, struct htx *htx, enum coding c)
{
	const int64_t len = declared_length(htx);
	const struct enc_opts o = {
		.coding = c, .level = ctx->p->algo[c].level, .lgwin = ctx->p->lgwin,
		.dict = ctx->p->dict, .size = len,
	};
	struct htx_sl *sl;

	ctx->enc = enc_new(&o);
	if (!ctx->enc)
		return;
	/* first what can fail: from there on it is another response */
	if (!http_add_header(htx, ist("content-encoding"), ist(coding_names[c]), 0))
		goto fail;
	if (!(msg->flags & HTTP_MSGF_TE_CHNK) &&
	    !http_add_header(htx, ist("transfer-encoding"), ist("chunked"), 0)) {
		del_header(htx, "content-encoding");
		goto fail;
	}
	del_header(htx, "content-length");
	new_bytes(htx);
	sl = http_get_stline(htx);
	sl->flags &= ~HTX_SL_F_CLEN;
	sl->flags |= HTX_SL_F_XFER_ENC | HTX_SL_F_CHNK;
	msg->flags &= ~HTTP_MSGF_CNT_LEN;
	msg->flags |= HTTP_MSGF_TE_CHNK | HTTP_MSGF_COMPRESSING;
	ctx->coding = c;
	/* A body of unknown length may be written bit by bit, for a client that
	 * waits for each. One with a length compresses better in one piece.
	 */
	ctx->flush = len < 0;
	run(ctx, s, f, msg->chn);
	return;
 fail:
	enc_free(ctx->enc);
	ctx->enc = NULL;
}

/************************** images **************************/

/* sends the image as it came */
static int release(struct ctx *ctx, struct stream *s, struct filter *f, struct channel *chn)
{
	if (ctx->job)
		pool_abandon(ctx->job, 0);
	ctx->job = NULL;
	ctx->first = ctx->orig;
	ctx->orig = NULL;
	ctx->ended = ctx->eom;
	run(ctx, s, f, chn);
	return 1;
}

/* The headers for a WebP image of <n> bytes. What can fail for lack of room
 * comes first: 0 means that they are still those of the original.
 */
static int webp_headers(struct htx *htx, size_t n)
{
	struct http_hdr_ctx h = { .blk = NULL };
	const int had_len = http_find_header(htx, ist("content-length"), &h, 1);
	char len[24];

	snprintf(len, sizeof(len), "%zu", n);
	if (!had_len && !http_add_header(htx, ist("content-length"), ist(len), 0))
		return 0;
	h.blk = NULL;
	if (!http_find_header(htx, ist("content-type"), &h, 1) ||
	    !http_replace_header_value(htx, &h, ist("image/webp"), 0)) {
		if (!had_len)
			del_header(htx, "content-length");
		return 0;
	}
	if (had_len) {
		/* it is a smaller number, which fits where the old one was */
		h.blk = NULL;
		if (!http_find_header(htx, ist("content-length"), &h, 1) ||
		    !http_replace_header_value(htx, &h, ist(len), 0))
			return -1;
	}
	del_header(htx, "transfer-encoding");
	new_bytes(htx);
	return 1;
}

/* sends <img> instead, which it takes over */
static int replace(struct ctx *ctx, struct stream *s, struct filter *f, struct http_msg *msg,
                   struct shared *img)
{
	struct htx *htx = htxbuf(&msg->chn->buf);
	const int ret = webp_headers(htx, img->b.n);
	struct htx_sl *sl;

	if (ret <= 0) {
		shared_put(img);
		return ret ? -1 : release(ctx, s, f, msg->chn);
	}
	sl = http_get_stline(htx);
	sl->flags &= ~(HTX_SL_F_CHNK | HTX_SL_F_XFER_ENC);
	sl->flags |= HTX_SL_F_CLEN;
	msg->flags &= ~HTTP_MSGF_TE_CHNK;
	msg->flags |= HTTP_MSGF_CNT_LEN;

	if (ctx->job)
		pool_abandon(ctx->job, 0);
	ctx->job = NULL;
	shared_put(ctx->orig);
	ctx->orig = NULL;
	ctx->first = img;
	ctx->out_bytes = img->b.n;
	ctx->is_webp = 1;
	ctx->ended = 1;
	run(ctx, s, f, msg->chn);
	return 1;
}

/* Takes what came of the body into <orig>. Returns 0 when it cannot be all of
 * a plain body: no memory, or trailers.
 */
static int collect(struct ctx *ctx, struct channel *chn)
{
	struct htx *htx = htx_from_buf(&chn->buf);
	struct htx_blk *blk = htx_get_first_blk(htx);
	struct ist v;
	int ok = 1;

	while (blk && htx_get_blk_type(blk) != HTX_BLK_EOH)
		blk = htx_get_next_blk(htx, blk);
	if (blk && (blk->flags & HTX_BLK_FL_EOM)) {
		blk->flags &= ~HTX_BLK_FL_EOM;
		ctx->eom = 1;
	}
	blk = blk ? htx_get_next_blk(htx, blk) : NULL;
	while (blk && ok) {
		if (htx_get_blk_type(blk) == HTX_BLK_DATA) {
			v = htx_get_blk_value(htx, blk);
			ok = rbuf_put(&ctx->orig->b, v.ptr, v.len);
			if (!ok)
				break;
		}
		/* EOT alone ends a chunked body; after trailers we do not get to it */
		else if (htx_get_blk_type(blk) != HTX_BLK_NOOP && htx_get_blk_type(blk) != HTX_BLK_EOT) {
			ok = 0;
			break;
		}
		if (blk->flags & HTX_BLK_FL_EOM)
			ctx->eom = 1;
		blk = htx_remove_blk(htx, blk);
	}
	/* what is held stays usable; the rest passes from the channel */
	ctx->orig->b.err = 0;
	shared_charge(ctx->orig);
	htx_to_buf(htx, &chn->buf);
	sc_have_room(chn_prod(chn));
	return ok;
}

static int server_failed(const struct stream *s, const struct channel *chn)
{
	return (htxbuf(&chn->buf)->flags & (HTX_FL_PARSING_ERROR | HTX_FL_PROCESSING_ERROR)) ||
	       (chn->flags & CF_READ_TIMEOUT) ||
	       (s->scb->flags & (SC_FL_ERROR | SC_FL_EOS | SC_FL_ABRT_DONE));
}

/* 0: wait, 1: go on, -1: error */
static int image_step(struct ctx *ctx, struct stream *s, struct filter *f, struct http_msg *msg)
{
	const struct profile *p = ctx->p;
	struct channel *chn = msg->chn;
	struct shared *img;
	int ret;

	if (ctx->state == S_COLLECT) {
		if (!collect(ctx, chn) || ctx->orig->b.n > p->webp_max)
			return release(ctx, s, f, chn);
		/* very large headers, which wait there, can fill the buffer: then
		 * nothing more would ever come in
		 */
		if (!ctx->eom)
			return server_failed(s, chn) || channel_htx_recv_max(chn, htxbuf(&chn->buf)) < MIN_ROOM ?
			       release(ctx, s, f, chn) : 0;
		if (ctx->orig->b.n < p->webp_min || !ctx->orig->b.n)
			return release(ctx, s, f, chn);
		ctx->in_bytes = ctx->orig->b.n;
		ret = pool_cached(&ctx->orig->b, &p->webp_opts, ctx->key, &img);
		if (ret == 1)
			return replace(ctx, s, f, msg, img);
		if (ret == 0)
			return release(ctx, s, f, chn);
		/* <orig> stays here for the case that the worker takes too long */
		ctx->job = pool_submit(s, &ctx->orig, &p->webp_opts, ctx->key);
		if (!ctx->job)
			return release(ctx, s, f, chn);
		ctx->entered = 0;
		ctx->state = S_CONVERT;
		chn->analyse_exp = tick_add(now_ms, p->webp_opts.timeout);
		return 0;
	}
	if (ctx->job->done) {
		if (ctx->job->ret == WEBP_OK) {
			img = ctx->job->out;
			ctx->job->out = NULL;
			return replace(ctx, s, f, msg, img);
		}
		return release(ctx, s, f, chn);
	}
	if (tick_is_expired(chn->analyse_exp, now_ms)) {
		pool_abandon(ctx->job, 1);
		ctx->job = NULL;
		return release(ctx, s, f, chn);
	}
	return 0;
}

/************************** callbacks **************************/

/* What the client accepts, after the http-request rules and before another
 * filter, such as HAProxy's compression with "offload", removes it.
 */
static int recode_pre_analyze(struct stream *s, struct filter *f, struct channel *chn, uint an_bit)
{
	struct ctx *ctx = f->ctx;
	struct htx *htx;
	struct http_hdr_ctx h = { .blk = NULL };

	if (an_bit != AN_REQ_HTTP_INNER)
		return 1;
	htx = htxbuf(&s->req.buf);
	accept_init(&ctx->ae);
	while (http_find_header(htx, ist("accept-encoding"), &h, 1))
		accept_encoding(&ctx->ae, h.value.ptr, h.value.len);
	h.blk = NULL;
	while (http_find_header(htx, ist("accept"), &h, 1))
		ctx->webp_ok |= accept_webp(h.value.ptr, h.value.len);
	ctx->p = pick_profile(s, f);
	if (ctx->p && ctx->p->offload)
		del_header(htx, "accept-encoding");
	return 1;
}

/* HAProxy's own compression decides at this point: tell it when we will */
static int recode_post_analyze(struct stream *s, struct filter *f, struct channel *chn, uint an_bit)
{
	struct ctx *ctx = f->ctx;
	struct http_msg *msg = &s->txn.http->rsp;
	int vary;

	if (an_bit != AN_RES_WAIT_HTTP)
		return 1;
	if (msg->flags & HTTP_MSGF_COMPRESSING)
		ctx->theirs = 1;
	else {
		ctx->p = pick_profile(s, f);
		if (ctx->p && pick_coding(ctx, s, msg, htxbuf(&chn->buf), &vary))
			msg->flags |= HTTP_MSGF_COMPRESSING;
	}
	return 1;
}

static int recode_headers(struct stream *s, struct filter *f, struct http_msg *msg)
{
	struct ctx *ctx = f->ctx;
	struct htx *htx = htxbuf(&msg->chn->buf);
	enum coding c;
	int64_t len;
	int vary;

	if (!(msg->chn->flags & CF_ISRESP))
		return 1;
	if (ctx->state == S_COLLECT || ctx->state == S_CONVERT)
		return image_step(ctx, s, f, msg);
	if (ctx->state != S_IDLE)
		return 1;
	if (istlen(get_var(s, "txn.recode.vary")))
		add_vary(htx, "Accept-Encoding");
	ctx->p = pick_profile(s, f);
	if (!ctx->p || ctx->theirs)
		return 1;

	if (ctx->p->webp && is_image(ctx->p, s, msg, htx)) {
		len = declared_length(htx);
		if (len >= 0 && (len < ctx->p->webp_min || len > ctx->p->webp_max))
			return 1;
		if (!add_vary(htx, "Accept") || !ctx->webp_ok || !pool_enter())
			return 1;
		ctx->entered = 1;
		ctx->orig = shared_new(len > 0 ? len : 0);
		if (!ctx->orig) {
			ctx_clear(ctx);
			return 1;
		}
		ctx->state = S_COLLECT;
		return image_step(ctx, s, f, msg);
	}
	c = pick_coding(ctx, s, msg, htx, &vary);
	if (vary && !add_vary(htx, "Accept-Encoding"))
		return 1;
	if (c)
		start_encoder(ctx, s, f, msg, htx, c);
	return 1;
}

static int recode_attach(struct stream *s, struct filter *f)
{
	struct ctx *ctx = calloc(1, sizeof(*ctx));

	if (!ctx)
		return -1;
	accept_init(&ctx->ae);
	f->ctx = ctx;
	f->pre_analyzers |= AN_REQ_HTTP_INNER;
	f->post_analyzers |= AN_RES_WAIT_HTTP;
	return 1;
}

static void recode_detach(struct stream *s, struct filter *f)
{
	struct ctx *ctx = f->ctx;

	if (!ctx)
		return;
	ctx_clear(ctx);
	free(ctx);
	f->ctx = NULL;
}

/* Something ended the analysis while the headers of an image waited: they must
 * not go out without the body we took.
 */
static int recode_end_analyze(struct stream *s, struct filter *f, struct channel *chn)
{
	struct ctx *ctx = f->ctx;
	struct htx *htx;

	if ((chn->flags & CF_ISRESP) && (ctx->state == S_COLLECT || ctx->state == S_CONVERT)) {
		htx = htx_from_buf(&chn->buf);
		channel_htx_truncate(chn, htx);
		htx_to_buf(htx, &chn->buf);
		channel_auto_close(chn);
		sc_schedule_abort(s->scb);
		sc_schedule_shutdown(s->scf);
		ctx->state = S_DONE;
		ctx_clear(ctx);
	}
	return 1;
}

static void recode_check_timeouts(struct stream *s, struct filter *f)
{
	if (tick_is_expired(s->res.analyse_exp, now_ms))
		s->pending_events |= STRM_EVT_MSG;
}

/************************** configuration **************************/

static int recode_init(struct proxy *px, struct flt_conf *fconf)
{
	fconf->flags |= FLT_CFG_FL_HTX;
	return 0;
}

static void recode_deinit(struct proxy *px, struct flt_conf *fconf)
{
	struct conf *conf = fconf->conf;

	if (conf)
		free(conf->name);
	free(conf);
	fconf->conf = NULL;
}

static int recode_check(struct proxy *px, struct flt_conf *fconf)
{
	struct conf *conf = fconf->conf;

	if (px->mode != PR_MODE_HTTP) {
		ha_alert("proxy '%s': the recode filter needs 'mode http'.\n", px->id);
		return 1;
	}
	conf->p = profile_find(conf->name, strlen(conf->name));
	if (!conf->p) {
		ha_alert("proxy '%s': filter recode: no recode-profile named '%s'.\n", px->id, conf->name);
		return 1;
	}
	return 0;
}

static struct flt_ops recode_ops = {
	.init = recode_init,
	.deinit = recode_deinit,
	.check = recode_check,
	.attach = recode_attach,
	.detach = recode_detach,
	.check_timeouts = recode_check_timeouts,
	.channel_pre_analyze = recode_pre_analyze,
	.channel_post_analyze = recode_post_analyze,
	.channel_end_analyze = recode_end_analyze,
	.http_headers = recode_headers,
	.http_payload = recode_payload,
	.http_end = recode_end,
};

static int recode_parse(char **args, int *cur_arg, struct proxy *px, struct flt_conf *fconf,
                        char **err, void *private)
{
	struct conf *conf;
	int i = *cur_arg + 1;

	if (!*args[i]) {
		memprintf(err, "'%s' expects the name of a recode-profile", args[*cur_arg]);
		return -1;
	}
	conf = calloc(1, sizeof(*conf));
	if (!conf || !(conf->name = strdup(args[i]))) {
		free(conf);
		memprintf(err, "out of memory");
		return -1;
	}
	*cur_arg = i + 1;
	fconf->id = recode_id;
	fconf->ops = &recode_ops;
	fconf->conf = conf;
	return 0;
}

static struct flt_kw_list recode_kws = { "RECODE", { }, {
	{ "recode", recode_parse, NULL },
	{ NULL, NULL, NULL },
}};

INITCALL1(STG_REGISTER, flt_register_keywords, &recode_kws);
