/* Accept and Accept-Encoding, RFC 9110 section 12.5 */
#include <string.h>
#include <strings.h>

#include "codec.h"

struct elem {
	const char *name;
	size_t len;
	int q;                  /* -1: malformed */
};

static int is_ws(char c)
{
	return c == ' ' || c == '\t';
}

/* "0" ["." 0*3DIGIT] / "1" ["." 0*3"0"] in thousandths, or -1 */
static int qvalue(const char *p, const char *end)
{
	int q, scale = 100;

	if (p == end || (*p != '0' && *p != '1'))
		return -1;
	q = (*p++ - '0') * 1000;
	if (p == end)
		return q;
	if (*p++ != '.' || end - p > 3)
		return -1;
	for (; p < end; p++, scale /= 10) {
		if (*p < '0' || *p > '9')
			return -1;
		q += (*p - '0') * scale;
	}
	return q <= 1000 ? q : -1;
}

/* the end of what starts at <p>: at <a> or <b>, but not inside a quoted string */
static const char *until(const char *p, const char *end, char a, char b)
{
	int quoted = 0;

	for (; p < end; p++) {
		if (quoted && *p == '\\' && p + 1 < end)
			p++;
		else if (*p == '"')
			quoted = !quoted;
		else if (!quoted && (*p == a || *p == b))
			break;
	}
	return p;
}

static const char *rtrim(const char *p, const char *end)
{
	while (end > p && is_ws(end[-1]))
		end--;
	return end;
}

/* the next element of a list; 0 at its end */
static int next(const char **pos, const char *end, struct elem *e)
{
	const char *p = *pos, *stop, *par;
	int seen = 0;

	while (p < end && (is_ws(*p) || *p == ','))
		p++;
	if (p == end)
		return 0;
	stop = until(p, end, ',', ';');
	e->name = p;
	e->len = rtrim(p, stop) - p;
	e->q = 1000;
	while (stop < end && *stop == ';') {
		for (par = stop + 1; par < end && is_ws(*par); par++)
			;
		stop = until(par, end, ',', ';');
		if (stop - par < 2 || (*par != 'q' && *par != 'Q') || par[1] != '=')
			continue;
		/* a second weight is ambiguous */
		e->q = seen++ ? -1 : qvalue(par + 2, rtrim(par + 2, stop));
	}
	*pos = stop;
	return 1;
}

static int is(const struct elem *e, const char *name)
{
	return e->len == strlen(name) && strncasecmp(e->name, name, e->len) == 0;
}

void accept_init(struct accept *a)
{
	a->q[COD_NONE] = a->q[COD_ZSTD] = a->q[COD_BR] = a->any = -1;
}

/* to be called for each such header line */
void accept_encoding(struct accept *a, const char *p, size_t n)
{
	const char *end = p + n;
	struct elem e;

	while (next(&p, end, &e)) {
		if (e.q < 0)
			continue;
		if (is(&e, "zstd"))
			a->q[COD_ZSTD] = e.q;
		else if (is(&e, "br"))
			a->q[COD_BR] = e.q;
		else if (is(&e, "*"))
			a->any = e.q;
	}
}

int accept_q(const struct accept *a, enum coding c)
{
	int q = a->q[c] >= 0 ? a->q[c] : a->any;

	return q > 0 ? q : 0;
}

/* Only when named: browsers send wildcards for formats they cannot show. */
int accept_webp(const char *p, size_t n)
{
	const char *end = p + n;
	struct elem e;

	while (next(&p, end, &e))
		if (e.q > 0 && is(&e, "image/webp"))
			return 1;
	return 0;
}
