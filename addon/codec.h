/* The parts that know nothing of HAProxy, so that tests can load them alone. */
#ifndef RECODE_CODEC_H
#define RECODE_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* a growing buffer; <err> sticks once memory ran out */
struct rbuf {
	uint8_t *p;
	size_t n, size;
	int err;
};

uint8_t *rbuf_room(struct rbuf *b, size_t n);   /* room for <n> more, or NULL */
int rbuf_put(struct rbuf *b, const void *p, size_t n);
void rbuf_fit(struct rbuf *b);                  /* gives back what is not used */
void rbuf_free(struct rbuf *b);

/************************** accept.c **************************/

enum coding { COD_NONE = 0, COD_ZSTD, COD_BR, COD_COUNT };

/* q-values in thousandths, -1 when not named */
struct accept {
	int q[COD_COUNT];
	int any;                /* that of "*" */
};

void accept_init(struct accept *a);
void accept_encoding(struct accept *a, const char *p, size_t n);
int accept_q(const struct accept *a, enum coding c);    /* 0: refused */
int accept_webp(const char *p, size_t n);

/************************** encode.c **************************/

struct ZSTD_CDict_s;

struct enc_opts {
	enum coding coding;
	int level;
	int lgwin;                              /* brotli */
	const struct ZSTD_CDict_s *dict;        /* zstd */
	int64_t size;                           /* of the whole input, or -1 */
};

enum enc_op { ENC_MORE, ENC_FLUSH, ENC_END };

struct enc;
struct enc *enc_new(const struct enc_opts *o);
int enc_run(struct enc *e, const void *p, size_t n, enum enc_op op, struct rbuf *out);
void enc_free(struct enc *e);
void enc_thread_deinit(void);

/************************** webp.c **************************/

struct webp_opts {
	int quality;            /* 0..100 */
	int method;             /* 0..6 */
	int png_lossless;
	int gif;
	uint32_t max_pixels;
	uint32_t gif_pixels;    /* of all frames together */
	uint32_t timeout;       /* ms, from when the work begins; 0 for none */
};

enum webp_ret {
	WEBP_OK = 0,
	WEBP_SKIP,              /* not something to convert */
	WEBP_BAD,               /* damaged, or out of memory */
	WEBP_STOPPED,           /* by the caller, or by the timeout */
};

/* <stop> is polled; the caller sets it to give up early */
enum webp_ret webp_convert(const uint8_t *in, size_t n, const struct webp_opts *o,
                           const int *stop, struct rbuf *out);

#endif
