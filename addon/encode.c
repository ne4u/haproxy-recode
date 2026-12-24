/* Brotli and Zstandard behind one streaming call */
#include <stdlib.h>
#include <string.h>

#include <brotli/encode.h>
#include <zstd.h>

#include "codec.h"

#define STEP            16384
#define CCTX_KEEP       8                       /* idle contexts per thread */
#define CCTX_MAX        (4 * 1024 * 1024)       /* larger ones are not kept */
/* RFC 9659: a decoder of "Content-Encoding: zstd" need not take more */
#define ZSTD_WINDOW_MAX 23

struct enc {
	enum coding coding;
	ZSTD_CCtx *z;
	BrotliEncoderState *br;
};

static __thread ZSTD_CCtx *idle[CCTX_KEEP];
static __thread int nb_idle;

uint8_t *rbuf_room(struct rbuf *b, size_t n)
{
	size_t size = b->size ? b->size : 4096;
	uint8_t *p;

	if (b->err)
		return NULL;
	if (b->size - b->n < n) {
		while (size - b->n < n)
			size *= 2;
		p = realloc(b->p, size);
		if (!p) {
			b->err = 1;
			return NULL;
		}
		b->p = p;
		b->size = size;
	}
	return b->p + b->n;
}

int rbuf_put(struct rbuf *b, const void *p, size_t n)
{
	uint8_t *to;

	if (!n)
		return !b->err;
	to = rbuf_room(b, n);
	if (!to)
		return 0;
	memcpy(to, p, n);
	b->n += n;
	return 1;
}

void rbuf_fit(struct rbuf *b)
{
	uint8_t *p = b->n && b->n < b->size ? realloc(b->p, b->n) : NULL;

	if (p) {
		b->p = p;
		b->size = b->n;
	}
}

void rbuf_free(struct rbuf *b)
{
	free(b->p);
	memset(b, 0, sizeof(*b));
}

static int zstd_init(struct enc *e, const struct enc_opts *o)
{
	e->z = nb_idle ? idle[--nb_idle] : ZSTD_createCCtx();
	if (!e->z)
		return 0;
	if (o->dict) {
		if (ZSTD_isError(ZSTD_CCtx_refCDict(e->z, o->dict)))
			return 0;
	}
	else {
		if (ZSTD_isError(ZSTD_CCtx_setParameter(e->z, ZSTD_c_compressionLevel, o->level)))
			return 0;
		/* only these levels go beyond it by themselves */
		if (o->level > 19 &&
		    ZSTD_isError(ZSTD_CCtx_setParameter(e->z, ZSTD_c_windowLog, ZSTD_WINDOW_MAX)))
			return 0;
	}
	return o->size < 0 || !ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(e->z, o->size));
}

static int br_init(struct enc *e, const struct enc_opts *o)
{
	int lgwin = o->lgwin;

	e->br = BrotliEncoderCreateInstance(NULL, NULL, NULL);
	if (!e->br)
		return 0;
	if (o->size > 0) {
		for (lgwin = BROTLI_MIN_WINDOW_BITS; lgwin < o->lgwin && o->size > (1LL << lgwin); )
			lgwin++;
		BrotliEncoderSetParameter(e->br, BROTLI_PARAM_SIZE_HINT,
		                          o->size < (1 << 30) ? o->size : 1 << 30);
	}
	/* 10 and 11 take so long that a block has to be small: a thread that
	 * compresses one serves nobody else
	 */
	if (o->level > 9 && !BrotliEncoderSetParameter(e->br, BROTLI_PARAM_LGBLOCK, 16))
		return 0;
	return BrotliEncoderSetParameter(e->br, BROTLI_PARAM_QUALITY, o->level) &&
	       BrotliEncoderSetParameter(e->br, BROTLI_PARAM_LGWIN, lgwin);
}

struct enc *enc_new(const struct enc_opts *o)
{
	struct enc *e = calloc(1, sizeof(*e));

	if (!e)
		return NULL;
	e->coding = o->coding;
	if (!(o->coding == COD_ZSTD ? zstd_init(e, o) : br_init(e, o))) {
		enc_free(e);
		return NULL;
	}
	return e;
}

static int zstd_run(struct enc *e, const void *p, size_t n, enum enc_op op, struct rbuf *out)
{
	static const ZSTD_EndDirective ops[] = { ZSTD_e_continue, ZSTD_e_flush, ZSTD_e_end };
	ZSTD_inBuffer in = { p, n, 0 };
	ZSTD_outBuffer o;
	size_t left;

	do {
		o.dst = rbuf_room(out, STEP);
		if (!o.dst)
			return 0;
		o.size = out->size - out->n;
		o.pos = 0;
		left = ZSTD_compressStream2(e->z, &o, &in, ops[op]);
		if (ZSTD_isError(left))
			return 0;
		out->n += o.pos;
	} while (in.pos < in.size || (op != ENC_MORE && left));
	return 1;
}

static int br_run(struct enc *e, const void *p, size_t n, enum enc_op op, struct rbuf *out)
{
	static const BrotliEncoderOperation ops[] = {
		BROTLI_OPERATION_PROCESS, BROTLI_OPERATION_FLUSH, BROTLI_OPERATION_FINISH,
	};
	const uint8_t *in = p, *res;
	size_t none, len;

	do {
		none = 0;
		if (!BrotliEncoderCompressStream(e->br, ops[op], &n, &in, &none, NULL, NULL))
			return 0;
		while (BrotliEncoderHasMoreOutput(e->br)) {
			len = 0;
			res = BrotliEncoderTakeOutput(e->br, &len);
			if (!rbuf_put(out, res, len))
				return 0;
		}
	} while (n || (op == ENC_END && !BrotliEncoderIsFinished(e->br)));
	return 1;
}

/* appends to <out> what comes of <p>; 0 on failure */
int enc_run(struct enc *e, const void *p, size_t n, enum enc_op op, struct rbuf *out)
{
	return e->coding == COD_ZSTD ? zstd_run(e, p, n, op, out) : br_run(e, p, n, op, out);
}

void enc_free(struct enc *e)
{
	if (!e)
		return;
	if (e->br)
		BrotliEncoderDestroyInstance(e->br);
	if (e->z) {
		if (nb_idle < CCTX_KEEP && ZSTD_sizeof_CCtx(e->z) <= CCTX_MAX &&
		    !ZSTD_isError(ZSTD_CCtx_reset(e->z, ZSTD_reset_session_and_parameters)))
			idle[nb_idle++] = e->z;
		else
			ZSTD_freeCCtx(e->z);
	}
	free(e);
}

void enc_thread_deinit(void)
{
	while (nb_idle)
		ZSTD_freeCCtx(idle[--nb_idle]);
}
