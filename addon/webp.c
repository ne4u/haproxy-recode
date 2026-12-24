/* JPEG, PNG and GIF to WebP. Runs on the worker threads only, never on HAProxy's. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <gif_lib.h>
#include <jpeglib.h>
#include <png.h>
#include <webp/encode.h>
#include <webp/mux.h>

#include "codec.h"

#define MAX_TIME  0x7f000000    /* ms, of an animation: leaves an int room for a frame more */
/* Pixels of an animated GIF's canvas, or of a still one tried lossless as well.
 * Either takes some 30 bytes for each, and libwebp cannot be stopped within a
 * frame of an animation. Also from where on other slow steps are avoided.
 */
#define GIF_CANVAS 4000000
#define MAX_SCANS 100           /* of a progressive JPEG: a tiny file can hold thousands */

struct image {
	uint8_t *px;
	uint32_t w, h;
	int comps;              /* 3 or 4 */
	int turn;               /* EXIF orientation, 1..8 */
	uint8_t *icc;
	size_t icc_len;
};

struct limit {
	const int *stop;
	uint64_t until;         /* ms, 0 for no limit */
};

static uint64_t clock_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int over(const struct limit *l)
{
	return __atomic_load_n(l->stop, __ATOMIC_RELAXED) || (l->until && clock_ms() >= l->until);
}

static int size_ok(uint32_t w, uint32_t h, const struct webp_opts *o)
{
	return w && h && w <= WEBP_MAX_DIMENSION && h <= WEBP_MAX_DIMENSION &&
	       (uint64_t)w * h <= o->max_pixels;
}

/************************** JPEG **************************/

struct jerr {
	struct jpeg_error_mgr mgr;
	struct jpeg_progress_mgr progress;
	const struct limit *lim;
	jmp_buf out;
};

static void jpeg_fail(j_common_ptr c)
{
	longjmp(((struct jerr *)c->err)->out, 1);
}

static void jpeg_quiet(j_common_ptr c, int level)
{
	/* a warning means damaged data: leave such a file as it is */
	if (level < 0)
		jpeg_fail(c);
}

static void jpeg_poll(j_common_ptr c)
{
	struct jerr *e = (struct jerr *)c->err;

	if (over(e->lim) ||
	    ((j_decompress_ptr)c)->input_scan_number > MAX_SCANS)
		jpeg_fail(c);
}

static uint32_t rd(const uint8_t *p, int n, int le)
{
	uint32_t v = 0;
	int i;

	for (i = 0; i < n; i++)
		v |= (uint32_t)p[i] << 8 * (le ? i : n - 1 - i);
	return v;
}

/* the orientation in EXIF data, 1 without one */
static int exif_turn(const uint8_t *p, size_t n)
{
	uint32_t ifd, cnt, i, v;
	int le;

	if (n < 8)
		return 1;
	if (memcmp(p, "II*\0", 4) != 0 && memcmp(p, "MM\0*", 4) != 0)
		return 1;
	le = *p == 'I';
	ifd = rd(p + 4, 4, le);
	if (ifd > n || n - ifd < 2)
		return 1;
	cnt = rd(p + ifd, 2, le);
	p += ifd + 2;
	n -= ifd + 2;
	for (i = 0; i < cnt && n >= 12; i++, p += 12, n -= 12) {
		if (rd(p, 2, le) != 0x0112)
			continue;
		v = rd(p + 8, 2, le);
		return rd(p + 2, 2, le) == 3 && v >= 1 && v <= 8 ? v : 1;
	}
	return 1;
}

static enum webp_ret jpeg_load(const uint8_t *in, size_t n, const struct webp_opts *o,
                               const struct limit *lim, struct image *img)
{
	struct jpeg_decompress_struct c;
	struct jerr err;
	jpeg_saved_marker_ptr m;
	JOCTET *icc = NULL;
	unsigned int icc_len = 0;
	JSAMPROW row;
	volatile enum webp_ret ret = WEBP_BAD;

	memset(&c, 0, sizeof(c));
	c.err = jpeg_std_error(&err.mgr);
	err.mgr.error_exit = jpeg_fail;
	err.mgr.emit_message = jpeg_quiet;
	err.lim = lim;
	if (setjmp(err.out)) {
		jpeg_destroy_decompress(&c);
		return ret;
	}
	jpeg_create_decompress(&c);
	memset(&err.progress, 0, sizeof(err.progress));
	err.progress.progress_monitor = jpeg_poll;
	c.progress = &err.progress;
	c.mem->max_memory_to_use = 512 * 1024 * 1024;
	jpeg_mem_src(&c, in, n);
	jpeg_save_markers(&c, JPEG_APP0 + 1, 0xffff);
	jpeg_save_markers(&c, JPEG_APP0 + 2, 0xffff);
	jpeg_read_header(&c, TRUE);
	/* CMYK needs colour management to look right */
	if (!size_ok(c.image_width, c.image_height, o) ||
	    c.jpeg_color_space == JCS_CMYK || c.jpeg_color_space == JCS_YCCK) {
		ret = WEBP_SKIP;
		jpeg_fail((j_common_ptr)&c);
	}
	for (m = c.marker_list; m && img->turn == 1; m = m->next)
		if (m->marker == JPEG_APP0 + 1 && m->data_length > 6 && memcmp(m->data, "Exif\0\0", 6) == 0)
			img->turn = exif_turn(m->data + 6, m->data_length - 6);
	if (jpeg_read_icc_profile(&c, &icc, &icc_len)) {
		img->icc = icc;
		img->icc_len = icc_len;
		/* a grey profile does not fit the RGB we make of it */
		if (c.num_components == 1)
			img->icc_len = 0;
	}
	c.out_color_space = JCS_RGB;
	jpeg_start_decompress(&c);
	img->w = c.output_width;
	img->h = c.output_height;
	img->comps = 3;
	img->px = malloc((size_t)img->w * img->h * 3);
	if (!img->px)
		jpeg_fail((j_common_ptr)&c);
	while (c.output_scanline < c.output_height) {
		row = img->px + (size_t)c.output_scanline * img->w * 3;
		jpeg_read_scanlines(&c, &row, 1);
	}
	jpeg_finish_decompress(&c);
	jpeg_destroy_decompress(&c);
	return WEBP_OK;
}

/************************** PNG **************************/

struct pngsrc {
	const uint8_t *p;
	size_t n;
};

static void png_get(png_structp png, png_bytep to, size_t n)
{
	struct pngsrc *s = png_get_io_ptr(png);

	if (n > s->n)
		png_error(png, "short");
	memcpy(to, s->p, n);
	s->p += n;
	s->n -= n;
}

static void png_fail(png_structp png, png_const_charp msg)
{
	longjmp(*(jmp_buf *)png_get_error_ptr(png), 1);
}

static void png_quiet(png_structp png, png_const_charp msg)
{
}

static int close_to(uint32_t v, uint32_t want)
{
	return v + 1000 >= want && v <= want + 1000;    /* a hundredth */
}

/* Whether the pixels, and an ICC profile, say all of how it looks. WebP has no
 * place for the other ways to describe colours, and browsers do not agree on
 * whether a PNG is to be turned: such files stay as they are, as do animations.
 */
static int png_plain(const uint8_t *p, size_t n)
{
	/* what sRGB is, in cHRM's terms: white, red, green, blue */
	static const uint32_t srgb[] = { 31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000 };
	const uint8_t *type, *data;
	uint32_t len, i;
	int known = 0, odd = 0, pixels = 0;

	for (p += 8, n -= 8; n >= 12; p += len + 12, n -= len + 12) {
		len = rd(p, 4, 0);
		type = p + 4;
		data = p + 8;
		if (len > n - 12)
			break;
		if (memcmp(type, "IDAT", 4) == 0)
			pixels = 1;
		else if (memcmp(type, "eXIf", 4) == 0) {
			if (exif_turn(data, len) != 1)
				return 0;
		}
		else if (pixels)
			continue;
		else if (memcmp(type, "acTL", 4) == 0)
			return 0;
		else if (memcmp(type, "cICP", 4) == 0) {
			/* sRGB, in full range */
			if (len != 4 || memcmp(data, "\x01\x0d\x00\x01", 4) != 0)
				return 0;
			known = 1;
		}
		else if (memcmp(type, "iCCP", 4) == 0 || memcmp(type, "sRGB", 4) == 0)
			known = 1;      /* these go before the two below */
		else if (memcmp(type, "gAMA", 4) == 0 && len == 4)
			odd |= !close_to(rd(data, 4, 0), 45455);
		else if (memcmp(type, "cHRM", 4) == 0 && len == 32)
			for (i = 0; i < 8; i++)
				odd |= !close_to(rd(data + 4 * i, 4, 0), srgb[i]);
	}
	return known || !odd;
}

static enum webp_ret png_load(const uint8_t *in, size_t n, const struct webp_opts *o,
                              const struct limit *lim, struct image *img)
{
	struct pngsrc src = { in, n };
	png_structp png;
	png_infop info = NULL;
	png_charp name;
	png_bytep icc;
	png_uint_32 icc_len;
	int comp, passes, pass;
	uint32_t y;
	jmp_buf out;
	volatile enum webp_ret ret = WEBP_BAD;

	if (!png_plain(in, n))
		return WEBP_SKIP;
	png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &out, png_fail, png_quiet);
	if (!png)
		return WEBP_BAD;
	if (setjmp(out)) {
		png_destroy_read_struct(&png, &info, NULL);
		return ret;
	}
	info = png_create_info_struct(png);
	if (!info)
		longjmp(out, 1);
	png_set_user_limits(png, WEBP_MAX_DIMENSION, WEBP_MAX_DIMENSION);
	png_set_read_fn(png, &src, png_get);
	png_read_info(png, info);
	img->w = png_get_image_width(png, info);
	img->h = png_get_image_height(png, info);
	if (!size_ok(img->w, img->h, o)) {
		ret = WEBP_SKIP;
		longjmp(out, 1);
	}
	if (png_get_color_type(png, info) & PNG_COLOR_MASK_COLOR &&
	    png_get_iCCP(png, info, &name, &comp, &icc, &icc_len) && icc_len) {
		img->icc = malloc(icc_len);
		if (!img->icc)
			longjmp(out, 1);
		memcpy(img->icc, icc, icc_len);
		img->icc_len = icc_len;
	}
	png_set_expand(png);
	png_set_scale_16(png);
	png_set_gray_to_rgb(png);
	passes = png_set_interlace_handling(png);
	png_read_update_info(png, info);
	img->comps = png_get_channels(png, info);
	if (img->comps != 3 && img->comps != 4)
		longjmp(out, 1);
	img->px = malloc((size_t)img->w * img->h * img->comps);
	if (!img->px)
		longjmp(out, 1);
	for (pass = 0; pass < passes; pass++)
		for (y = 0; y < img->h; y++) {
			if (over(lim))
				longjmp(out, 1);
			png_read_row(png, img->px + (size_t)y * img->w * img->comps, NULL);
		}
	png_read_end(png, NULL);
	png_destroy_read_struct(&png, &info, NULL);
	return WEBP_OK;
}

/************************** WebP **************************/

/* Turns the pixels the way the EXIF data, which gets lost, says. */
static int turn(struct image *img)
{
	const uint32_t w = img->w, h = img->h;
	const int t = img->turn, swap = t >= 5;
	const uint32_t nw = swap ? h : w, nh = swap ? w : h;
	uint8_t *to, *q;
	uint32_t x, y, sx, sy;

	if (t == 1)
		return 1;
	q = to = malloc((size_t)w * h * 3);
	if (!to)
		return 0;
	for (y = 0; y < nh; y++)
		for (x = 0; x < nw; x++, q += 3) {
			sx = swap ? y : x;
			sy = swap ? x : y;
			if (t == 2 || t == 3 || t == 7 || t == 8)
				sx = w - 1 - sx;
			if (t == 3 || t == 4 || t == 6 || t == 7)
				sy = h - 1 - sy;
			memcpy(q, img->px + ((size_t)sy * w + sx) * 3, 3);
		}
	free(img->px);
	img->px = to;
	img->w = nw;
	img->h = nh;
	return 1;
}

static int sink(const uint8_t *p, size_t n, const WebPPicture *pic)
{
	return rbuf_put(pic->custom_ptr, p, n);
}

static int progress(int percent, const WebPPicture *pic)
{
	return !over(pic->user_data);
}

/* without the profile, a photo of a wide-gamut camera looks dull */
static int add_icc(struct rbuf *out, const struct image *img)
{
	WebPData bits = { out->p, out->n }, icc = { img->icc, img->icc_len }, all = { 0 };
	WebPMux *mux = WebPMuxCreate(&bits, 0);
	int ok;

	ok = mux && WebPMuxSetChunk(mux, "ICCP", &icc, 0) == WEBP_MUX_OK &&
	     WebPMuxAssemble(mux, &all) == WEBP_MUX_OK;
	WebPMuxDelete(mux);
	if (ok) {
		out->n = 0;
		ok = rbuf_put(out, all.bytes, all.size);
	}
	WebPDataClear(&all);
	return ok;
}

/************************** GIF **************************/

struct gifsrc {
	const uint8_t *p;
	size_t n;
};

struct anim {
	GifFileType *gif;
	WebPAnimEncoder *enc;
	WebPPicture pic;
	uint8_t *px;            /* the canvas, RGBA */
	uint8_t *back;          /* what to go back to after a frame, or NULL */
	uint8_t *line;
	int w, h;
	int clear;              /* some of the canvas was seen transparent */
};

static int gif_get(GifFileType *gif, GifByteType *to, int n)
{
	struct gifsrc *s = gif->UserData;

	if (n < 0 || (size_t)n > s->n)
		return 0;
	memcpy(to, s->p, n);
	s->p += n;
	s->n -= n;
	return n;
}

/* Counts the frames without decoding them, so that nothing is spent on a file
 * with too many, and finds how often to play them. 0 for a file that is cut or
 * damaged. One that only lacks the trailer is common, and fine.
 */
static size_t gif_scan(const uint8_t *in, size_t n, int *loops)
{
	size_t at = 13, frames = 0;
	int looping;

	*loops = 1;
	if (in[10] & 0x80)
		at += 3 << ((in[10] & 7) + 1);
	while (at < n && in[at] != 0x3b) {
		looping = 0;
		if (in[at] == 0x21) {
			looping = n - at > 14 && in[at + 1] == 0xff && in[at + 2] == 11 &&
			          (memcmp(in + at + 3, "NETSCAPE2.0", 11) == 0 ||
			           memcmp(in + at + 3, "ANIMEXTS1.0", 11) == 0);
			at += 2;
		}
		else if (in[at] == 0x2c && n - at > 10) {
			at += (in[at + 9] & 0x80 ? 3 << ((in[at + 9] & 7) + 1) : 0) + 11;
			frames++;
		}
		else
			return 0;
		while (at < n && in[at]) {
			/* GIF counts the repetitions, WebP the rounds; 0 is for ever */
			if (looping && in[at] == 3 && n - at > 3 && in[at + 1] == 1) {
				*loops = rd(in + at + 2, 2, 1);
				if (*loops && *loops < 65535)
					++*loops;
			}
			at += in[at] + 1;
		}
		if (at >= n)
			return 0;
		at++;
	}
	return at > n ? 0 : frames;
}

/* takes what an extension says of the next frame */
static int gif_extension(GifFileType *gif, GraphicsControlBlock *gcb)
{
	GifByteType *ext;
	int code;

	if (DGifGetExtension(gif, &code, &ext) != GIF_OK)
		return 0;
	if (code == GRAPHICS_EXT_FUNC_CODE && ext)
		DGifExtensionToGCB(ext[0], ext + 1, gcb);
	while (ext)
		if (DGifGetExtensionNext(gif, &ext) != GIF_OK)
			return 0;
	return 1;
}

/* decodes a frame onto the canvas */
static enum webp_ret gif_draw(struct anim *a, const GraphicsControlBlock *gcb, const struct limit *lim)
{
	static const int first[] = { 0, 4, 2, 1, 0 }, step[] = { 8, 8, 4, 2, 1 };
	const GifImageDesc *d = &a->gif->Image;
	const ColorMapObject *map = d->ColorMap ? d->ColorMap : a->gif->SColorMap;
	const int last = d->Interlace ? 3 : 4;
	const GifColorType *c;
	uint8_t *q;
	int pass, x, y;

	if (!map)
		return WEBP_SKIP;
	for (pass = d->Interlace ? 0 : 4; pass <= last; pass++)
		for (y = first[pass]; y < d->Height; y += step[pass]) {
			if (over(lim) ||
			    DGifGetLine(a->gif, a->line, d->Width) != GIF_OK)
				return WEBP_BAD;
			q = a->px + ((size_t)(d->Top + y) * a->w + d->Left) * 4;
			for (x = 0; x < d->Width; x++, q += 4) {
				if (a->line[x] == gcb->TransparentColor || a->line[x] >= map->ColorCount)
					continue;
				c = &map->Colors[a->line[x]];
				q[0] = c->Red;
				q[1] = c->Green;
				q[2] = c->Blue;
				q[3] = 255;
			}
		}
	return WEBP_OK;
}

static enum webp_ret gif_frame(struct anim *a, const GraphicsControlBlock *gcb, const WebPConfig *cfg,
                               const struct limit *lim, int time)
{
	const GifImageDesc *d = &a->gif->Image;
	const size_t size = (size_t)a->w * a->h * 4;
	size_t i;
	/* 4 is a common mistake for 3, and browsers take it as such */
	const int undo = gcb->DisposalMode == DISPOSE_PREVIOUS || gcb->DisposalMode == 4;
	enum webp_ret ret;
	int y;

	/* browsers do not agree on frames that reach beyond the canvas */
	if (d->Width <= 0 || d->Height <= 0 || d->Left < 0 || d->Top < 0 ||
	    d->Width > a->w - d->Left || d->Height > a->h - d->Top)
		return WEBP_SKIP;
	if (undo) {
		if (!a->back && !(a->back = malloc(size)))
			return WEBP_BAD;
		memcpy(a->back, a->px, size);
	}
	ret = gif_draw(a, gcb, lim);
	if (ret != WEBP_OK)
		return ret;
	if (!a->enc)
		return WEBP_OK;         /* a single one: the canvas is all we want */
	for (i = 3; i < size && !a->clear; i += 4)
		a->clear = !a->px[i];
	if (!WebPPictureImportRGBA(&a->pic, a->px, a->w * 4) ||
	    !WebPAnimEncoderAdd(a->enc, &a->pic, time, cfg))
		return WEBP_BAD;
	if (undo)
		memcpy(a->px, a->back, size);
	else if (gcb->DisposalMode == DISPOSE_BACKGROUND)
		/* to transparent, whatever background colour the file names */
		for (y = 0; y < d->Height; y++)
			memset(a->px + ((size_t)(d->Top + y) * a->w + d->Left) * 4, 0, (size_t)d->Width * 4);
	return WEBP_OK;
}

/* Leaves a single frame on the canvas, and makes an animation of more. */
static enum webp_ret gif_run(struct anim *a, size_t frames, int loops, const struct webp_opts *o,
                             const struct limit *lim, struct rbuf *out)
{
	const GraphicsControlBlock none = { .TransparentColor = NO_TRANSPARENT_COLOR };
	GraphicsControlBlock gcb = none;
	WebPAnimEncoderOptions eo;
	WebPData all = { 0 };
	WebPConfig cfg;
	GifRecordType type;
	enum webp_ret ret;
	int time = 0, ok;

	if (!WebPConfigInit(&cfg) || !WebPAnimEncoderOptionsInit(&eo))
		return WEBP_BAD;
	cfg.quality = o->quality;
	cfg.method = o->method;
	eo.allow_mixed = 1;             /* lossless where that is smaller */
	eo.anim_params.loop_count = loops;
	a->pic.use_argb = 1;
	a->pic.width = a->w;
	a->pic.height = a->h;
	a->px = calloc((size_t)a->w * a->h, 4);
	a->line = malloc(a->w);
	if (frames > 1)
		a->enc = WebPAnimEncoderNew(a->w, a->h, &eo);
	if (!a->px || !a->line || (frames > 1 && !a->enc))
		return WEBP_BAD;

	while (frames) {
		if (DGifGetRecordType(a->gif, &type) != GIF_OK)
			return WEBP_BAD;
		if (type == EXTENSION_RECORD_TYPE) {
			if (!gif_extension(a->gif, &gcb))
				return WEBP_BAD;
			continue;
		}
		if (type != IMAGE_DESC_RECORD_TYPE || DGifGetImageDesc(a->gif) != GIF_OK)
			return WEBP_BAD;
		ret = gif_frame(a, &gcb, &cfg, lim, time);
		if (ret != WEBP_OK)
			return ret;
		/* hundredths of a second; browsers take 0 and 1 for 10 */
		time += gcb.DelayTime <= 1 ? 100 : gcb.DelayTime * 10;
		if (time > MAX_TIME)
			return WEBP_SKIP;
		gcb = none;
		frames--;
	}
	if (!a->enc)
		return WEBP_OK;
	ok = WebPAnimEncoderAdd(a->enc, NULL, time, NULL) && WebPAnimEncoderAssemble(a->enc, &all) &&
	     rbuf_put(out, all.bytes, all.size);
	WebPDataClear(&all);
	/* libwebp looks for transparent pixels in the frames, but not at what
	 * they leave when cleared, and viewers then show black there
	 */
	if (ok && a->clear && out->n > 20 && memcmp(out->p + 12, "VP8X", 4) == 0)
		out->p[20] |= ALPHA_FLAG;
	return ok ? WEBP_OK : WEBP_BAD;
}

/* an animation goes to <out>, a still image to <img> */
static enum webp_ret gif_load(const uint8_t *in, size_t n, const struct webp_opts *o,
                              const struct limit *lim, struct image *img, struct rbuf *out)
{
	struct gifsrc src = { in, n };
	struct anim a = { .w = rd(in + 6, 2, 1), .h = rd(in + 8, 2, 1) };
	int loops;
	const size_t frames = gif_scan(in, n, &loops);
	const uint64_t canvas = (uint64_t)a.w * a.h;
	enum webp_ret ret;

	if (!frames || !WebPPictureInit(&a.pic))
		return WEBP_BAD;
	if (!size_ok(a.w, a.h, o) || frames > o->gif_pixels / canvas ||
	    (frames > 1 && canvas > GIF_CANVAS))
		return WEBP_SKIP;
	a.gif = DGifOpen(&src, gif_get, NULL);
	if (!a.gif)
		return WEBP_BAD;
	ret = gif_run(&a, frames, loops, o, lim, out);
	if (ret == WEBP_OK && !a.enc) {
		img->px = a.px;
		img->w = a.w;
		img->h = a.h;
		img->comps = 4;
		a.px = NULL;
	}
	WebPAnimEncoderDelete(a.enc);
	WebPPictureFree(&a.pic);
	free(a.px);
	free(a.back);
	free(a.line);
	DGifCloseFile(a.gif, NULL);
	return ret;
}

/* <both>: tries lossless as well, and takes the smaller one */
static int encode(struct image *img, const struct webp_opts *o, int lossless, int both,
                  const struct limit *lim, struct rbuf *out)
{
	struct rbuf other = { 0 }, tmp;
	WebPConfig cfg;
	WebPPicture pic;
	int ok;

	if (!WebPConfigInit(&cfg) || !WebPPictureInit(&pic))
		return 0;
	cfg.method = o->method;
	pic.use_argb = lossless || both;
	pic.width = img->w;
	pic.height = img->h;
	pic.writer = sink;
	pic.progress_hook = progress;
	pic.user_data = (void *)lim;
	ok = img->comps == 4 ? WebPPictureImportRGBA(&pic, img->px, img->w * 4)
	                     : WebPPictureImportRGB(&pic, img->px, img->w * 3);
	free(img->px);
	img->px = NULL;
	/* libwebp cannot be stopped while it packs the transparency, which takes
	 * many seconds for a large picture above this method, and below one
	 */
	if (cfg.method > 4 && (uint64_t)img->w * img->h > GIF_CANVAS && ok && WebPPictureHasTransparency(&pic))
		cfg.method = 4;
	if (lossless || both) {
		cfg.lossless = 1;
		cfg.quality = 75;       /* effort, in this mode */
		pic.custom_ptr = out;
		ok = ok && WebPEncode(&cfg, &pic);
	}
	if (!lossless) {
		cfg.lossless = 0;
		cfg.quality = o->quality;
		pic.custom_ptr = &other;
		ok = ok && WebPEncode(&cfg, &pic);
		if (ok && (!both || other.n < out->n)) {
			tmp = *out;
			*out = other;
			other = tmp;
		}
	}
	rbuf_free(&other);
	WebPPictureFree(&pic);
	return ok && (!img->icc_len || add_icc(out, img));
}

enum webp_ret webp_convert(const uint8_t *in, size_t n, const struct webp_opts *o,
                           const int *stop, struct rbuf *out)
{
	const struct limit lim = { stop, o->timeout ? clock_ms() + o->timeout : 0 };
	struct image img = { .turn = 1 };
	enum webp_ret ret = WEBP_SKIP;
	int lossless = 0, both = 0;

	if (n > 3 && memcmp(in, "\xff\xd8\xff", 3) == 0)
		ret = jpeg_load(in, n, o, &lim, &img);
	else if (n > 8 && memcmp(in, "\x89PNG\r\n\x1a\n", 8) == 0) {
		lossless = o->png_lossless;
		ret = png_load(in, n, o, &lim, &img);
	}
	else if (o->gif && n > 13 && (memcmp(in, "GIF87a", 6) == 0 || memcmp(in, "GIF89a", 6) == 0)) {
		ret = gif_load(in, n, o, &lim, &img, out);
		both = (uint64_t)img.w * img.h <= GIF_CANVAS;
	}
	if (ret == WEBP_OK && img.px)
		ret = turn(&img) && encode(&img, o, lossless, both, &lim, out) ? WEBP_OK : WEBP_BAD;
	free(img.px);
	free(img.icc);
	return ret != WEBP_OK && over(&lim) ? WEBP_STOPPED : ret;
}
