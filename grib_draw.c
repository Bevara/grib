/*
 *  GRIB weather fields drawn as one RGB picture - see grib_draw.h.
 *
 *  Nothing in the file is trusted: a grid is counted before anything is
 *  allocated, the values it needs are known to be there, and the number of
 *  points, of sections and of decoded values is bounded for the whole file.
 *
 *  Octets are numbered from 1 in the WMO manual, and so they are here: OCT(p, n)
 *  is octet n of the section at p.
 */

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>
#include <openjpeg.h>
#include <libaec.h>

#include "grib_draw.h"
#include "viridis.h"

/* The grids of today reach 25 million points (radar mosaics at 1 km). The
 * values are held in double precision: 268 MB at most. */
#define MAX_POINTS ((uint64_t)1 << 25)
/* A field that packs its values in less than that is refused beyond the first
 * million points: nothing real does, and a damaged file would ask for memory
 * that its few bytes do not justify. */
#define FREE_POINTS ((uint64_t)1 << 20)
#define MAX_POINTS_PER_BYTE 4096
/* For the whole file, over the fields that fail before one is decoded. */
#define MAX_WORK (3 * MAX_POINTS)
#define MAX_SECTIONS (1 << 20)

/* The longest side of the picture, and the length small grids are enlarged to. */
#define MAX_SIDE 4096
#define MIN_SIDE 512
#define MISSING_GREY 128

#define OCT(p, n) ((p) + (n) - 1)

struct GribImage
{
	unsigned int cols, rows;
	int scan;                   /* the scanning mode, table 3.4 of edition 2 */
	double *values;             /* in the order of the file, NaN when missing */
	double constant;            /* when values is NULL */
	double low, high;           /* the range of the colours */
	unsigned int step, zoom;    /* one point out of step, or zoom pixels a point */
	unsigned int width, height;
	char about[GRIB_TEXT];
};

/* What is kept over the messages of a file. */
typedef struct
{
	uint64_t work;              /* values that may still be decoded */
	int sections;               /* sections that may still be read */
	char *refused;
} Reader;

/* How the values of a field are stored. */
typedef struct
{
	unsigned int cols, rows;
	int scan;
	const unsigned char *bitmap;    /* one bit per point, or NULL */
	uint64_t bitmap_bytes;
	uint64_t count;                 /* values stored, as announced */
	double ref, bin, dec;           /* value = (ref + stored * bin) * dec */
	unsigned int bits;
	const unsigned char *data;
	uint64_t size;
} Field;

/* ------------------------------------------------------------------------- */
/* Small things                                                              */
/* ------------------------------------------------------------------------- */

static uint64_t be(const unsigned char *p, int bytes)
{
	uint64_t v = 0;
	int i;
	for (i = 0; i < bytes; i++)
		v = v << 8 | p[i];
	return v;
}

static uint32_t u16(const unsigned char *p) { return (uint32_t)be(p, 2); }
static uint32_t u24(const unsigned char *p) { return (uint32_t)be(p, 3); }
static uint32_t u32(const unsigned char *p) { return (uint32_t)be(p, 4); }

/* GRIB writes a negative number as its absolute value and a sign bit. */
static int64_t sign_magnitude(const unsigned char *p, int bytes)
{
	uint64_t v = be(p, bytes), sign = (uint64_t)1 << (8 * bytes - 1);
	return v & sign ? -(int64_t)(v & (sign - 1)) : (int64_t)v;
}

static double ieee32(const unsigned char *p)
{
	uint32_t v = u32(p);
	float f;
	memcpy(&f, &v, 4);
	return f;
}

static double ieee64(const unsigned char *p)
{
	uint64_t v = be(p, 8);
	double f;
	memcpy(&f, &v, 8);
	return f;
}

/* IBM System/360: base 16, and a mantissa of 24 bits. */
static double ibm32(const unsigned char *p)
{
	uint32_t v = u32(p);
	double f = ldexp((double)(v & 0xFFFFFF), 4 * ((int)(v >> 24 & 0x7F) - 64) - 24);
	return v >> 31 ? -f : f;
}

static double power_of_ten(int n)
{
	double p = 1;
	int i, m = n < 0 ? -n : n;
	if (m > 400)
		m = 400;
	for (i = 0; i < m; i++)
		p *= 10;
	return p;
}

static double unscale(const Field *f, double stored, double ten)
{
	double v = f->ref + stored * f->bin;
	return f->dec < 0 ? v * ten : v / ten;
}

/* n bits, 32 at most, from bit at. The caller knows that they are there. */
static uint32_t get_bits(const unsigned char *p, uint64_t at, unsigned int n)
{
	uint64_t v = 0;
	unsigned int have = 0, skip = (unsigned int)(at & 7);
	if (!n)
		return 0;
	p += at >> 3;
	while (have < skip + n)
	{
		v = v << 8 | *p++;
		have += 8;
	}
	v >>= have - skip - n;
	return (uint32_t)(v & (((uint64_t)1 << n) - 1));
}

/* Keeps the first reason only, and gives the error back. */
static int refuse(Reader *r, int err, const char *format, ...)
{
	if (!r->refused[0])
	{
		va_list args;
		va_start(args, format);
		vsnprintf(r->refused, GRIB_TEXT, format, args);
		va_end(args);
	}
	return err;
}

static int damaged(Reader *r, const char *what)
{
	return refuse(r, GRIB_ERR_BITSTREAM, "%s: truncated or damaged", what);
}

/* Room for n values that come from size bytes. */
static int new_values(Reader *r, uint64_t n, uint64_t size, double **out)
{
	if (n > MAX_POINTS || (n > FREE_POINTS && (n - FREE_POINTS) / MAX_POINTS_PER_BYTE > size))
		return refuse(r, GRIB_ERR_UNSUPPORTED, "%llu values in %llu bytes: too many",
		              (unsigned long long)n, (unsigned long long)size);
	if (n > r->work)
		return refuse(r, GRIB_ERR_BITSTREAM, "Too many damaged fields");
	r->work -= n;
	*out = (double *)malloc((size_t)(n ? n : 1) * sizeof(double));
	return *out ? GRIB_OK : refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
}

/* ------------------------------------------------------------------------- */
/* Packings. Each one fills n values from f->data.                           */
/* ------------------------------------------------------------------------- */

static int unpack_simple(Reader *r, const Field *f, uint64_t n, double **out)
{
	double ten = power_of_ten((int)f->dec), *v;
	uint64_t i;
	int err;
	if (f->bits > 32)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Values of %u bits are not supported", f->bits);
	if (n * f->bits > f->size * 8)
		return damaged(r, "Data section");
	if ((err = new_values(r, n, f->size, out)) != GRIB_OK)
		return err;
	v = *out;
	for (i = 0; i < n; i++)
		v[i] = unscale(f, get_bits(f->data, i * f->bits, f->bits), ten);
	return GRIB_OK;
}

static int unpack_ieee(Reader *r, const Field *f, int precision, uint64_t n, double **out)
{
	uint64_t i;
	int err;
	if (precision != 1 && precision != 2)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Floating point of precision %d (template 5.4) is not supported", precision);
	if (n * 4 * precision > f->size)
		return damaged(r, "Data section");
	if ((err = new_values(r, n, f->size, out)) != GRIB_OK)
		return err;
	for (i = 0; i < n; i++)
		(*out)[i] = precision == 1 ? ieee32(f->data + 4 * i) : ieee64(f->data + 8 * i);
	return GRIB_OK;
}

/* Complex packing (templates 5.2 and 5.3): groups that each have a reference,
 * a width and a length, then the values of each group on its own width. With
 * spatial differencing the values are the differences of the first or second
 * order, less their minimum, of the values that are not missing. */
static int unpack_complex(Reader *r, const Field *f, const unsigned char *s5, int order, uint64_t n, double **out)
{
	unsigned int missing = *OCT(s5, 23);
	uint64_t groups = u32(OCT(s5, 32));
	unsigned int width_ref = *OCT(s5, 36), width_bits = *OCT(s5, 37);
	uint64_t length_ref = u32(OCT(s5, 38));
	unsigned int length_step = *OCT(s5, 42), length_bits = *OCT(s5, 47);
	uint64_t length_last = u32(OCT(s5, 43));
	const unsigned char *d = f->data, *refs, *widths, *lengths, *packed;
	uint64_t left = f->size, need, g, i, sum = 0, used = 0, at = 0, seen = 0;
	/* wraps around on damaged data, as unsigned numbers may */
	uint64_t first[2] = {0, 0}, least = 0, before = 0, last = 0;
	double ten = power_of_ten((int)f->dec), *v;
	int err, k;

	if (missing > 2)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Missing value management %u (template 5.%d) is not supported", missing, order ? 3 : 2);
	if (f->bits > 32 || width_bits > 32 || length_bits > 32)
		return damaged(r, "Groups of the complex packing");

	if (order)
	{
		int bytes = *OCT(s5, 49);
		if (bytes > 8 || (uint64_t)bytes * (order + 1) > left)
			return damaged(r, "Spatial differencing");
		if (bytes)
		{
			for (k = 0; k < order; k++, d += bytes)
				first[k] = be(d, bytes);
			least = (uint64_t)sign_magnitude(d, bytes);
			d += bytes;
		}
		left -= (uint64_t)bytes * (order + 1);
	}

	/* A group may be empty in theory, but no more than one a value. */
	if (!groups || groups > n)
		return damaged(r, "Groups of the complex packing");
	need = (groups * f->bits + 7) / 8 + (groups * width_bits + 7) / 8 + (groups * length_bits + 7) / 8;
	if (need > left)
		return damaged(r, "Groups of the complex packing");
	refs = d;
	widths = refs + (groups * f->bits + 7) / 8;
	lengths = widths + (groups * width_bits + 7) / 8;
	packed = d + need;
	left -= need;

#define GROUP_WIDTH(g) (width_ref + (uint64_t)get_bits(widths, (g) * width_bits, width_bits))
#define GROUP_LENGTH(g) ((g) == groups - 1 ? length_last : length_ref + (uint64_t)length_step * get_bits(lengths, (g) * length_bits, length_bits))

	if (groups > r->work)
		return refuse(r, GRIB_ERR_BITSTREAM, "Too many damaged fields");
	r->work -= groups;
	for (g = 0; g < groups; g++)
	{
		uint64_t w = GROUP_WIDTH(g), l = GROUP_LENGTH(g);
		sum += l;
		if (w > 32 || sum > n)
			return damaged(r, "Groups of the complex packing");
		used += w * l;
	}
	if (sum != n || used > left * 8)
		return damaged(r, "Data section");
	if ((err = new_values(r, n, f->size, out)) != GRIB_OK)
		return err;

	v = *out;
	for (g = 0; g < groups; g++)
	{
		uint64_t ref = get_bits(refs, g * f->bits, f->bits), l = GROUP_LENGTH(g);
		unsigned int w = (unsigned int)GROUP_WIDTH(g);
		/* Missing values are the highest numbers the group can hold, or its
		 * reference can when the group has no width. */
		uint64_t highest = ((uint64_t)1 << (w ? w : f->bits)) - 1;
		for (i = 0; i < l; i++, v++)
		{
			uint64_t x = get_bits(packed, at, w), test = w ? x : ref;
			at += w;
			if (missing && (test == highest || (missing == 2 && test + 1 == highest)))
			{
				*v = NAN;
				continue;
			}
			x += ref;
			if (order)
			{
				if (seen < (uint64_t)order)
					x = first[seen];
				else
					x += least + (order == 1 ? last : 2 * last - before);
				before = last;
				last = x;
				seen++;
			}
			*v = unscale(f, (double)(int64_t)x, ten);
		}
	}
	return GRIB_OK;
}

/* --- JPEG 2000 ----------------------------------------------------------- */

/* The allocator of OpenJPEG, which these functions replace at link time: the
 * library believes what a codestream says of its tiles, layers and precincts,
 * and a damaged one asks for gigabytes. */
#define ALLOC_ROOM 64
static size_t j2k_left;

typedef struct
{
	void *block;
	size_t size;
} AllocHeader;

static void *limited_alloc(size_t size, int clear)
{
	unsigned char *block, *p;
	AllocHeader h;
	if (!size || size > j2k_left)
		return NULL;
	block = (unsigned char *)(clear ? calloc(1, size + ALLOC_ROOM) : malloc(size + ALLOC_ROOM));
	if (!block)
		return NULL;
	p = block + ALLOC_ROOM - ((uintptr_t)block & 31);
	h.block = block;
	h.size = size;
	memcpy(p - sizeof(h), &h, sizeof(h));
	j2k_left -= size;
	return p;
}

static void limited_free(void *p)
{
	AllocHeader h;
	if (!p)
		return;
	memcpy(&h, (unsigned char *)p - sizeof(h), sizeof(h));
	j2k_left += h.size;
	free(h.block);
}

static void *limited_realloc(void *p, size_t size)
{
	AllocHeader h;
	void *q;
	if (!p)
		return limited_alloc(size, 0);
	memcpy(&h, (unsigned char *)p - sizeof(h), sizeof(h));
	q = limited_alloc(size, 0);
	if (!q)
		return NULL;
	memcpy(q, p, h.size < size ? h.size : size);
	limited_free(p);
	return q;
}

void *opj_malloc(size_t size) { return limited_alloc(size, 0); }
void *opj_calloc(size_t n, size_t size) { return size && n > SIZE_MAX / size ? NULL : limited_alloc(n * size, 1); }
void *opj_realloc(void *p, size_t size) { return limited_realloc(p, size); }
void opj_free(void *p) { limited_free(p); }
void *opj_aligned_malloc(size_t size) { return limited_alloc(size, 0); }
void *opj_aligned_realloc(void *p, size_t size) { return limited_realloc(p, size); }
void *opj_aligned_32_malloc(size_t size) { return limited_alloc(size, 0); }
void *opj_aligned_32_realloc(void *p, size_t size) { return limited_realloc(p, size); }
void opj_aligned_free(void *p) { limited_free(p); }

typedef struct
{
	const unsigned char *data;
	size_t size, at;
} Memory;

static OPJ_SIZE_T memory_read(void *buffer, OPJ_SIZE_T n, void *user)
{
	Memory *m = (Memory *)user;
	if (m->at >= m->size)
		return (OPJ_SIZE_T)-1;
	if (n > m->size - m->at)
		n = m->size - m->at;
	memcpy(buffer, m->data + m->at, n);
	m->at += n;
	return n;
}

static OPJ_OFF_T memory_skip(OPJ_OFF_T n, void *user)
{
	Memory *m = (Memory *)user;
	if (n < 0)
		return -1;
	if ((uint64_t)n > m->size - m->at)
		n = (OPJ_OFF_T)(m->size - m->at);
	m->at += (size_t)n;
	return n ? n : -1;
}

static OPJ_BOOL memory_seek(OPJ_OFF_T n, void *user)
{
	Memory *m = (Memory *)user;
	if (n < 0 || (uint64_t)n > m->size)
		return OPJ_FALSE;
	m->at = (size_t)n;
	return OPJ_TRUE;
}

static int unpack_jpeg2000(Reader *r, const Field *f, uint64_t n, double **out)
{
	const unsigned char *d = f->data;
	double ten = power_of_ten((int)f->dec);
	uint64_t i, w, h, tw, th;
	opj_dparameters_t params;
	opj_codec_t *codec = NULL;
	opj_stream_t *stream = NULL;
	opj_image_t *image = NULL;
	Memory m;
	int err;

	/* The size, before the library makes anything of it: one component of n
	 * samples, in a reasonable number of tiles. SIZ always comes first. */
	if (f->size < 45 || u32(d) != 0xFF4FFF51)
		return damaged(r, "JPEG 2000 codestream");
	w = (uint64_t)u32(d + 8) - u32(d + 16);
	h = (uint64_t)u32(d + 12) - u32(d + 20);
	if (u32(d + 8) <= u32(d + 16) || u32(d + 12) <= u32(d + 20) || w > MAX_POINTS || h > MAX_POINTS
	    || w * h != n || u16(d + 40) != 1 || d[43] != 1 || d[44] != 1)
		return refuse(r, GRIB_ERR_BITSTREAM, "The JPEG 2000 picture does not have the size of the field");
	if (!u32(d + 24) || !u32(d + 28))
		return damaged(r, "JPEG 2000 codestream");
	tw = ((uint64_t)u32(d + 8) + u32(d + 24) - 1) / u32(d + 24);
	th = ((uint64_t)u32(d + 12) + u32(d + 28) - 1) / u32(d + 28);
	if (tw > 1024 || th > 1024 || tw * th > 1024)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "More than 1024 tiles in a JPEG 2000 picture");

	/* counts the values twice: the pictures of the library are for nothing when
	 * they are damaged */
	if (n > r->work)
		return refuse(r, GRIB_ERR_BITSTREAM, "Too many damaged fields");
	r->work -= n;

	m.data = d;
	m.size = (size_t)f->size;
	m.at = 0;
	j2k_left = ((size_t)32 << 20) + (size_t)n * 16;
	opj_set_default_decoder_parameters(&params);
	codec = opj_create_decompress(OPJ_CODEC_J2K);
	stream = opj_stream_create(65536, OPJ_TRUE);
	if (codec && stream)
	{
		opj_stream_set_user_data(stream, &m, NULL);
		opj_stream_set_user_data_length(stream, m.size);
		opj_stream_set_read_function(stream, memory_read);
		opj_stream_set_skip_function(stream, memory_skip);
		opj_stream_set_seek_function(stream, memory_seek);
		if (opj_setup_decoder(codec, &params) && opj_read_header(stream, codec, &image)
		    && image->numcomps == 1 && (uint64_t)image->comps[0].w * image->comps[0].h == n
		    && opj_decode(codec, stream, image) && image->comps[0].data)
			err = new_values(r, n, f->size, out);
		else
			err = damaged(r, "JPEG 2000 codestream");
	}
	else
		err = refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
	if (err == GRIB_OK)
		for (i = 0; i < n; i++)
			(*out)[i] = unscale(f, image->comps[0].data[i], ten);
	opj_image_destroy(image);
	if (stream)
		opj_stream_destroy(stream);
	if (codec)
		opj_destroy_codec(codec);
	return err;
}

/* --- PNG ----------------------------------------------------------------- */

/* The chunks IDAT, one after the other. */
typedef struct
{
	const unsigned char *data;
	uint64_t size, at;          /* at: the next chunk */
	z_stream z;
} PngReader;

static int png_next_idat(PngReader *p)
{
	while (p->size - p->at >= 12)
	{
		uint64_t length = u32(p->data + p->at);
		const unsigned char *chunk = p->data + p->at + 4;
		if (length > p->size - p->at - 12)
			return 0;
		p->at += length + 12;
		if (!memcmp(chunk, "IEND", 4))
			return 0;
		if (!memcmp(chunk, "IDAT", 4) && length)
		{
			p->z.next_in = (Bytef *)(chunk + 4);
			p->z.avail_in = (uInt)length;
			return 1;
		}
	}
	return 0;
}

static int png_read_row(PngReader *p, unsigned char *row, size_t bytes)
{
	p->z.next_out = row;
	p->z.avail_out = (uInt)bytes;
	while (p->z.avail_out)
	{
		int e;
		if (!p->z.avail_in && !png_next_idat(p))
			return 0;
		e = inflate(&p->z, Z_NO_FLUSH);
		if (e == Z_STREAM_END)
			return !p->z.avail_out;
		if (e != Z_OK)
			return 0;
	}
	return 1;
}

/* Undoes the filter of a row; line[-bpp .. -1] and above[-bpp .. -1] are zero. */
static int png_unfilter(int filter, unsigned char *line, const unsigned char *above, size_t bytes, int bpp)
{
	size_t i;
	for (i = 0; i < bytes; i++)
	{
		int a = line[(ptrdiff_t)i - bpp], b = above[i], c = above[(ptrdiff_t)i - bpp], add;
		switch (filter)
		{
		case 0: add = 0; break;
		case 1: add = a; break;
		case 2: add = b; break;
		case 3: add = (a + b) / 2; break;
		case 4:
		{
			int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c);
			add = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
			break;
		}
		default: return 0;
		}
		line[i] = (unsigned char)(line[i] + add);
	}
	return 1;
}

/* A field in PNG has one value per pixel: a level of grey, or the three or four
 * bytes of a colour. No palette, no interlacing. */
static int unpack_png(Reader *r, const Field *f, uint64_t n, double **out)
{
	static const unsigned char head[16] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
	const unsigned char *d = f->data;
	double ten = power_of_ten((int)f->dec), *v;
	unsigned char *rows;
	uint64_t w, h, x, y;
	unsigned int bits;
	size_t bytes, stride;
	PngReader p;
	int err;

	if (f->size < 33 || memcmp(d, head, 16))
		return damaged(r, "PNG picture");
	w = u32(d + 16);
	h = u32(d + 20);
	if (!w || !h || w > MAX_POINTS || h > MAX_POINTS || w * h != n)
		return refuse(r, GRIB_ERR_BITSTREAM, "The PNG picture does not have the size of the field");
	bits = d[24];
	if ((bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16)
	    || (d[25] != 0 && !(bits == 8 && (d[25] == 2 || d[25] == 6))) || d[26] || d[27] || d[28])
		return refuse(r, GRIB_ERR_UNSUPPORTED, "PNG picture of colour type %d, %u bits, interlacing %d: not supported", d[25], bits, d[28]);
	if (d[25])
		bits = d[25] == 2 ? 24 : 32;
	/* Deflate cannot do better than 1032 to 1. */
	if ((w * bits + 7) / 8 * h / 1032 > f->size)
		return damaged(r, "PNG picture");

	bytes = (size_t)((w * bits + 7) / 8);
	stride = bytes + 8;
	/* two rows, each after 8 bytes of which the last ones stay at zero but for
	 * the number of the filter, taken out of the way when read */
	rows = (unsigned char *)calloc(2, stride);
	if (!rows)
		return refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
	memset(&p, 0, sizeof(p));
	p.data = d;
	p.size = f->size;
	p.at = 8;
	if (inflateInit(&p.z) != Z_OK)
	{
		free(rows);
		return refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
	}
	err = new_values(r, n, f->size, out);
	v = *out;
	for (y = 0; y < h && err == GRIB_OK; y++)
	{
		unsigned char *line = rows + (y & 1) * stride + 8;
		const unsigned char *above = rows + (~y & 1) * stride + 8;
		int filter;
		if (!png_read_row(&p, line - 1, bytes + 1))
		{
			err = damaged(r, "PNG picture");
			break;
		}
		filter = line[-1];
		line[-1] = 0;
		if (!png_unfilter(filter, line, above, bytes, bits < 8 ? 1 : (int)bits / 8))
		{
			err = damaged(r, "PNG picture");
			break;
		}
		for (x = 0; x < w; x++)
			*v++ = unscale(f, get_bits(line, x * bits, bits), ten);
	}
	inflateEnd(&p.z);
	free(rows);
	return err;
}

/* --- CCSDS 121.0-B ------------------------------------------------------- */

struct vector_t;

/* The list of offsets libaec can keep for a random access, which is never asked
 * for here. Without it the module would hold the messages of the library's own,
 * and import exit(), which no solver has. */
struct vector_t *vector_create(void) { return NULL; }
void vector_destroy(struct vector_t *v) { (void)v; }
size_t vector_size(struct vector_t *v) { (void)v; return 0; }
void vector_push_back(struct vector_t *v, size_t x) { (void)v; (void)x; }
size_t *vector_data(struct vector_t *v) { (void)v; return NULL; }

static int unpack_ccsds(Reader *r, const Field *f, const unsigned char *s5, uint64_t n, double **out)
{
	unsigned char buffer[4096];
	double ten = power_of_ten((int)f->dec), *v;
	struct aec_stream s;
	unsigned int bytes = f->bits <= 8 ? 1 : f->bits <= 16 ? 2 : 4;
	uint64_t done = 0;
	int err;

	if (f->bits > 32)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Values of %u bits are not supported", f->bits);
	memset(&s, 0, sizeof(s));
	s.bits_per_sample = f->bits;
	s.block_size = *OCT(s5, 23);
	s.rsi = u16(OCT(s5, 24));
	/* The samples come out as this file wants them, not as the writer had them. */
	s.flags = (*OCT(s5, 22) & (AEC_DATA_SIGNED | AEC_DATA_PREPROCESS | AEC_RESTRICTED | AEC_PAD_RSI)) | AEC_DATA_MSB;
	if ((s.block_size != 8 && s.block_size != 16 && s.block_size != 32 && s.block_size != 64) || !s.rsi || s.rsi > 4096)
		return refuse(r, GRIB_ERR_BITSTREAM, "CCSDS packing with blocks of %u values, %u by %u: not valid", s.block_size, s.rsi, s.rsi);
	if (s.flags & AEC_DATA_SIGNED)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "CCSDS packing of signed values (template 5.42) is not supported");
	if ((err = new_values(r, n, f->size, out)) != GRIB_OK)
		return err;
	if (aec_decode_init(&s) != AEC_OK)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "CCSDS packing: parameters that are not supported");
	s.next_in = f->data;
	s.avail_in = (size_t)f->size;
	v = *out;
	while (done < n && err == GRIB_OK)
	{
		size_t want = (size_t)(n - done > sizeof(buffer) / bytes ? sizeof(buffer) / bytes : n - done), i;
		s.next_out = buffer;
		s.avail_out = want * bytes;
		if (aec_decode(&s, AEC_NO_FLUSH) != AEC_OK || s.avail_out)
			err = damaged(r, "CCSDS data");
		else
			for (i = 0; i < want; i++)
				*v++ = unscale(f, (double)be(buffer + i * bytes, (int)bytes), ten);
		done += want;
	}
	aec_decode_end(&s);
	return err;
}

/* ------------------------------------------------------------------------- */
/* From a field to the image                                                 */
/* ------------------------------------------------------------------------- */

static uint64_t count_bits(const unsigned char *p, uint64_t n)
{
	uint64_t i, c = 0;
	for (i = 0; i < n / 8; i++)
	{
		unsigned int b = p[i];
		for (; b; b &= b - 1)
			c++;
	}
	for (i = n & ~(uint64_t)7; i < n; i++)
		c += p[i >> 3] >> (7 - (i & 7)) & 1;
	return c;
}

/* The grid, whatever the edition; scan has the bits of edition 2. */
static int check_grid(Reader *r, const Field *f)
{
	uint64_t n = (uint64_t)f->cols * f->rows;
	if (!n)
		return refuse(r, GRIB_ERR_BITSTREAM, "Empty grid, %u x %u", f->cols, f->rows);
	if (f->cols > MAX_POINTS || f->rows > MAX_POINTS || n > MAX_POINTS)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Grid of %u x %u points: too large", f->cols, f->rows);
	if (f->scan & 0x0F)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Staggered rows (scanning mode 0x%02x) are not supported", f->scan);
	if (f->bitmap && f->bitmap_bytes < (n + 7) / 8)
		return damaged(r, "Bitmap");
	return GRIB_OK;
}

/* packing: the number of a template of section 5; s5: that section, NULL in
 * edition 1, which has the simple packing only. */
static int decode_field(Reader *r, const Field *f, int packing, const unsigned char *s5, GribImage **img)
{
	uint64_t points = (uint64_t)f->cols * f->rows, present = points, stored, i;
	double *values = NULL, constant = 0;
	int err = GRIB_OK, is_constant;
	GribImage *g;

	if (f->bitmap)
	{
		if (points / 64 > r->work)
			return refuse(r, GRIB_ERR_BITSTREAM, "Too many damaged fields");
		r->work -= points / 64;
		present = count_bits(f->bitmap, points);
	}
	stored = s5 ? f->count : present;
	if (stored < present || (stored > present && !f->bitmap))
		return refuse(r, GRIB_ERR_BITSTREAM, "%llu values for %llu points",
		              (unsigned long long)stored, (unsigned long long)present);

	/* No bits at all: every value is the reference. Groups may still have a
	 * width. */
	is_constant = packing == 4 ? 0 : packing == 2 || packing == 3 ? !u32(OCT(s5, 32)) : !f->bits;
	if (is_constant)
	{
		constant = unscale(f, 0, power_of_ten((int)f->dec));
		if (!isfinite(constant))
			constant = NAN;
		if (f->bitmap)
		{
			/* the bitmap has a bit a point: nothing more to check */
			if ((err = new_values(r, points, f->bitmap_bytes, &values)) == GRIB_OK)
				for (i = 0; i < present; i++)
					values[i] = constant;
		}
	}
	else if (f->bitmap && !present)
	{
		/* everything is missing, and the bitmap says it alone */
		constant = NAN;
	}
	else
	{
		/* What the bitmap keeps is decoded in place, then spread. A field with
		 * more values than the bitmap has points does not have room for that. */
		if (stored > points)
			return refuse(r, GRIB_ERR_BITSTREAM, "%llu values for %llu points",
			              (unsigned long long)stored, (unsigned long long)points);
		switch (packing)
		{
		case 0: err = unpack_simple(r, f, stored, &values); break;
		case 2: err = unpack_complex(r, f, s5, 0, stored, &values); break;
		case 3: err = unpack_complex(r, f, s5, *OCT(s5, 48), stored, &values); break;
		case 4: err = unpack_ieee(r, f, *OCT(s5, 12), stored, &values); break;
		case 40: err = unpack_jpeg2000(r, f, stored, &values); break;
		case 41: err = unpack_png(r, f, stored, &values); break;
		default: err = unpack_ccsds(r, f, s5, stored, &values); break;
		}
		if (err == GRIB_OK && f->bitmap && stored < points)
		{
			double *all = (double *)realloc(values, (size_t)points * sizeof(double));
			if (all)
				values = all;
			else
				err = refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
		}
	}
	if (err != GRIB_OK)
	{
		free(values);
		return err;
	}
	if (values)
	{
		if (f->bitmap)
		{
			/* from the end: a value never moves towards the start */
			uint64_t from = present;
			for (i = points; i-- > 0;)
				values[i] = f->bitmap[i >> 3] >> (7 - (i & 7)) & 1 ? values[--from] : NAN;
		}
		for (i = 0; i < points; i++)
			if (!isfinite(values[i]))
				values[i] = NAN;
	}

	g = (GribImage *)calloc(1, sizeof(*g));
	if (!g)
	{
		free(values);
		return refuse(r, GRIB_ERR_MEMORY, "Not enough memory");
	}
	g->cols = f->cols;
	g->rows = f->rows;
	g->scan = f->scan;
	g->values = values;
	g->constant = constant;
	*img = g;
	return GRIB_OK;
}

/* ------------------------------------------------------------------------- */
/* Edition 2                                                                 */
/* ------------------------------------------------------------------------- */

static int read_grid2(Reader *r, const unsigned char *s3, uint32_t size, Field *f)
{
	unsigned int template_number, scan_at;
	if (*OCT(s3, 6))
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Predefined grid (source of grid definition %u) is not supported", *OCT(s3, 6));
	template_number = u16(OCT(s3, 13));
	switch (template_number)
	{
	case 0:     /* latitude and longitude */
	case 40:    /* Gaussian */
		scan_at = 72;
		break;
	case 10:    /* Mercator */
		scan_at = 60;
		break;
	case 20:    /* polar stereographic */
	case 30:    /* Lambert conformal */
		scan_at = 65;
		break;
	default:
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Grid definition template 3.%u is not supported", template_number);
	}
	if (size < scan_at)
		return damaged(r, "Grid definition section");
	f->cols = u32(OCT(s3, 31));
	f->rows = u32(OCT(s3, 35));
	f->scan = *OCT(s3, scan_at);
	if (*OCT(s3, 11) || f->cols == 0xFFFFFFFF || f->rows == 0xFFFFFFFF)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Reduced grid (template 3.%u, rows of various lengths) is not supported", template_number);
	if ((uint64_t)f->cols * f->rows != u32(OCT(s3, 7)))
		return refuse(r, GRIB_ERR_BITSTREAM, "%u points in a grid of %u x %u", u32(OCT(s3, 7)), f->cols, f->rows);
	return check_grid(r, f);
}

static int read_field2(Reader *r, const unsigned char *s3, uint32_t size3, const unsigned char *s5, uint32_t size5,
                       Field *f, GribImage **img)
{
	unsigned int packing = u16(OCT(s5, 10)), need;
	int err = read_grid2(r, s3, size3, f);
	if (err != GRIB_OK)
		return err;
	switch (packing)
	{
	case 0: need = 21; break;
	case 2: need = 47; break;
	case 3: need = 49; break;
	case 4: need = 12; break;
	case 40: need = 23; break;
	case 41: need = 21; break;
	case 42: need = 25; break;
	default:
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Data representation template 5.%u is not supported", packing);
	}
	if (size5 < need)
		return damaged(r, "Data representation section");
	f->count = u32(OCT(s5, 6));
	if (packing != 4)
	{
		f->ref = ieee32(OCT(s5, 12));
		f->bin = ldexp(1, (int)sign_magnitude(OCT(s5, 16), 2));
		f->dec = (double)sign_magnitude(OCT(s5, 18), 2);
		f->bits = *OCT(s5, 20);
	}
	if (packing == 3 && *OCT(s5, 48) != 1 && *OCT(s5, 48) != 2)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Spatial differencing of order %u (template 5.3) is not supported", *OCT(s5, 48));
	err = decode_field(r, f, (int)packing, s5, img);
	if (err == GRIB_OK)
		snprintf((*img)->about, GRIB_TEXT, "edition 2, grid template 3.%u, data template 5.%u, %u x %u points",
		         u16(OCT(s3, 13)), packing, f->cols, f->rows);
	return err;
}

static int read_message2(Reader *r, const unsigned char *m, size_t size, uint64_t *length, GribImage **img)
{
	const unsigned char *s3 = NULL, *s5 = NULL, *bitmap = NULL;
	uint32_t size3 = 0, size5 = 0;
	uint64_t bitmap_bytes = 0, at = 16, end;
	int masked = -1;            /* the bitmap applies; -1: no section 6 yet */
	int err = GRIB_ERR_BITSTREAM;

	if (size < 16)
		return damaged(r, "Indicator section");
	*length = be(OCT(m, 9), 8);
	end = *length < size ? *length : size;

	/* Sections 2 to 7, 3 to 7 or 4 to 7 are repeated for the next fields. */
	while (end >= 4 && at <= end - 4)
	{
		const unsigned char *s = m + at;
		uint32_t n = u32(s);
		if (!memcmp(s, "7777", 4))
			return refuse(r, err, "A message without a field");
		if (end - at < 5 || n < 5 || n > end - at)
			return damaged(r, *length > size ? "File" : "Message");
		if (!r->sections)
			return refuse(r, GRIB_ERR_BITSTREAM, "Too many sections");
		r->sections--;
		switch (s[4])
		{
		case 3:
			s3 = n >= 14 ? s : NULL;
			size3 = n;
			break;
		case 5:
			s5 = n >= 11 ? s : NULL;
			size5 = n;
			break;
		case 6:
			if (n < 6)
				return damaged(r, "Bitmap section");
			masked = *OCT(s, 6);
			if (masked == 0)
			{
				bitmap = OCT(s, 7);
				bitmap_bytes = n - 6;
			}
			break;
		case 7:
			if (!s3 || !s5 || masked < 0)
				err = refuse(r, GRIB_ERR_BITSTREAM, "Data without the sections that describe it");
			else if (masked != 0 && masked < 254)
				err = refuse(r, GRIB_ERR_UNSUPPORTED, "Bitmap %d, predefined by the originating centre, is not supported", masked);
			else if (masked == 254 && !bitmap)
				err = refuse(r, GRIB_ERR_BITSTREAM, "Refers to a previous bitmap, and there is none");
			else
			{
				Field f;
				memset(&f, 0, sizeof(f));
				if (masked != 255)
				{
					f.bitmap = bitmap;
					f.bitmap_bytes = bitmap_bytes;
				}
				f.data = s + 5;
				f.size = n - 5;
				err = read_field2(r, s3, size3, s5, size5, &f, img);
			}
			if (err == GRIB_OK)
				return err;
			break;
		default:
			break;
		}
		at += n;
	}
	return refuse(r, err, "Message: truncated or damaged");
}

/* ------------------------------------------------------------------------- */
/* Edition 1                                                                 */
/* ------------------------------------------------------------------------- */

static int read_message1(Reader *r, const unsigned char *m, size_t size, uint64_t *length, GribImage **img)
{
	const unsigned char *pds, *gds, *bds;
	uint64_t at = 8, end;
	uint32_t n;
	Field f;
	int flags, err;

	memset(&f, 0, sizeof(f));
	*length = u24(OCT(m, 5));
	/* Beyond 8 MB the length is in units of 120 bytes, and the one of the data
	 * section is the excess over the "7777", an ECMWF convention: see below. */
	end = *length & 0x800000 ? (*length & 0x7FFFFF) * 120 : *length;
	if (end > size)
		end = size;

#define SECTION1(p, least, name) \
	if (end < at || end - at < (least)) return damaged(r, name); \
	p = m + at; \
	n = u24(p); \
	if (n < (least) || n > end - at) return damaged(r, name); \
	at += n;

	SECTION1(pds, 28, "Product definition section")
	f.dec = (double)sign_magnitude(OCT(pds, 27), 2);
	flags = *OCT(pds, 8);
	if (!(flags & 0x80))
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Predefined grid %u, without its description, is not supported (edition 1)", *OCT(pds, 7));

	SECTION1(gds, 28, "Grid description section")
	switch (*OCT(gds, 6))
	{
	case 0:     /* latitude and longitude */
	case 1:     /* Mercator */
	case 3:     /* Lambert conformal */
	case 4:     /* Gaussian */
	case 5:     /* polar stereographic */
		break;
	default:
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Grid of type %u is not supported (edition 1)", *OCT(gds, 6));
	}
	f.cols = u16(OCT(gds, 7));
	f.rows = u16(OCT(gds, 9));
	f.scan = *OCT(gds, 28) & 0xE0;
	if (f.cols == 0xFFFF || f.rows == 0xFFFF)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Reduced grid (rows of various lengths) is not supported (edition 1)");

	if (flags & 0x40)
	{
		const unsigned char *bms;
		SECTION1(bms, 6, "Bitmap section")
		if (u16(OCT(bms, 5)))
			return refuse(r, GRIB_ERR_UNSUPPORTED, "Bitmap %u, predefined by the originating centre, is not supported", u16(OCT(bms, 5)));
		f.bitmap = OCT(bms, 7);
		f.bitmap_bytes = n - 6;
	}
	if ((err = check_grid(r, &f)) != GRIB_OK)
		return err;

	if (end < at || end - at < 11)
		return damaged(r, "Binary data section");
	bds = m + at;
	n = u24(bds);
	if (*length & 0x800000)
	{
		*length = (*length & 0x7FFFFF) * 120;
		if (n < 120 && n < *length)
		{
			*length = *length + 4 - n;
			if (*length > size || *length < at + 15)
				return damaged(r, "Binary data section");
			n = (uint32_t)(*length - at - 4);
		}
	}
	if (n < 11 || n > end - at)
		return damaged(r, "Binary data section");
	flags = *OCT(bds, 4);
	if (flags & 0x80)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Spherical harmonics are not supported (edition 1)");
	if (flags & 0x50)
		return refuse(r, GRIB_ERR_UNSUPPORTED, "Second-order packing and matrices are not supported (edition 1)");
	f.bin = ldexp(1, (int)sign_magnitude(OCT(bds, 5), 2));
	/* the lowest number there is, how ECMWF writes a field that is missing */
	f.ref = u32(OCT(bds, 7)) == 0xFFFFFFFF ? NAN : ibm32(OCT(bds, 7));
	f.bits = *OCT(bds, 11);
	f.data = OCT(bds, 12);
	f.size = n - 11;
	err = decode_field(r, &f, 0, NULL, img);
	if (err == GRIB_OK)
		snprintf((*img)->about, GRIB_TEXT, "edition 1, grid of type %u, simple packing, %u x %u points",
		         *OCT(gds, 6), f.cols, f.rows);
	return err;
}

/* ------------------------------------------------------------------------- */
/* The colours                                                               */
/* ------------------------------------------------------------------------- */

/* Where a point of the picture is in the file. The picture has the north at the
 * top and goes from west to east; on a projected grid, along its own axes. */
static uint64_t point_at(const GribImage *g, unsigned int col, unsigned int row)
{
	uint64_t i = g->scan & 0x80 ? g->cols - 1 - col : col;
	uint64_t j = g->scan & 0x40 ? g->rows - 1 - row : row;
	/* lines of points: the rows, or the columns when they are consecutive */
	uint64_t line = g->scan & 0x20 ? i : j, at = g->scan & 0x20 ? j : i, length = g->scan & 0x20 ? g->rows : g->cols;
	/* every other line may run the other way */
	if (g->scan & 0x10 && line & 1)
		at = length - 1 - at;
	return line * length + at;
}

/* A number that is in the order of the double. */
static uint64_t order_key(double x)
{
	uint64_t b;
	memcpy(&b, &x, 8);
	return b >> 63 ? ~b : b | (uint64_t)1 << 63;
}

/* The value of rank k among those that are not missing, sixteen bits at a
 * time: exact, in four passes, without a copy. */
static double of_rank(const double *v, uint64_t n, uint64_t k, uint32_t *histogram)
{
	uint64_t prefix = 0, key, i;
	double x;
	int shift;
	for (shift = 48; shift >= 0; shift -= 16)
	{
		uint32_t b;
		memset(histogram, 0, 65536 * sizeof(*histogram));
		for (i = 0; i < n; i++)
		{
			if (isnan(v[i]))
				continue;
			key = order_key(v[i]);
			if (shift == 48 || key >> (shift + 16) == prefix)
				histogram[key >> shift & 0xFFFF]++;
		}
		for (b = 0; b < 65535 && k >= histogram[b]; b++)
			k -= histogram[b];
		prefix = prefix << 16 | b;
	}
	key = prefix >> 63 ? prefix & ~((uint64_t)1 << 63) : ~prefix;
	memcpy(&x, &key, 8);
	return x;
}

/* The percentile, interpolated between the two values around it. */
static double percentile(const double *v, uint64_t n, uint64_t present, double p, uint32_t *histogram)
{
	double at = (double)(present - 1) * p, a, b, t;
	uint64_t k = (uint64_t)at;
	t = at - (double)k;
	a = of_rank(v, n, k, histogram);
	if (t <= 0 || k + 1 >= present)
		return a;
	b = of_rank(v, n, k + 1, histogram);
	return a * (1 - t) + b * t;
}

/* From 2 to 98 % of the values, or from the lowest to the highest when these
 * two are the same: a field of rain is zero nearly everywhere. */
static int find_range(GribImage *g)
{
	uint64_t n = (uint64_t)g->cols * g->rows, present = 0, i;
	double low = INFINITY, high = -INFINITY;
	uint32_t *histogram;

	if (!g->values)
		return GRIB_OK;
	for (i = 0; i < n; i++)
		if (!isnan(g->values[i]))
		{
			present++;
			if (g->values[i] < low)
				low = g->values[i];
			if (g->values[i] > high)
				high = g->values[i];
		}
	if (!present)
		return GRIB_OK;
	histogram = (uint32_t *)malloc(65536 * sizeof(*histogram));
	if (!histogram)
		return GRIB_ERR_MEMORY;
	g->low = percentile(g->values, n, present, 0.02, histogram);
	g->high = percentile(g->values, n, present, 0.98, histogram);
	free(histogram);
	if (!(g->low < g->high))
	{
		g->low = low;
		g->high = high;
	}
	return GRIB_OK;
}

/* ------------------------------------------------------------------------- */

/* The next "GRIB" from at, size when there is none. */
static size_t find_message(const unsigned char *data, size_t size, size_t at)
{
	while (at < size && size - at >= 8)
	{
		const unsigned char *p = (const unsigned char *)memchr(data + at, 'G', size - at - 7);
		if (!p)
			break;
		at = (size_t)(p - data);
		if (!memcmp(p, "GRIB", 4) && (p[7] == 1 || p[7] == 2))
			return at;
		at++;
	}
	return size;
}

int grib_probe(const unsigned char *data, size_t size)
{
	/* A bulletin has a heading of a few dozen bytes in front of the message. */
	if (find_message(data, size < 256 ? size : 256, 0) < (size < 256 ? size : 256))
		return 1;
	return size < 8 && !memcmp(data, "GRIB", size < 4 ? size : 4) ? -1 : 0;
}

int grib_open(const unsigned char *data, size_t size, GribImage **img,
              unsigned int *width, unsigned int *height, char refused[GRIB_TEXT])
{
	Reader r;
	GribImage *g = NULL;
	size_t at = 0;
	unsigned int side;
	int err = GRIB_ERR_NOT_GRIB, first = GRIB_OK;

	*img = NULL;
	refused[0] = 0;
	r.work = MAX_WORK;
	r.sections = MAX_SECTIONS;
	r.refused = refused;
	while ((at = find_message(data, size, at)) < size)
	{
		uint64_t length = 0;
		err = data[at + 7] == 2 ? read_message2(&r, data + at, size - at, &length, &g)
		                        : read_message1(&r, data + at, size - at, &length, &g);
		if (err == GRIB_OK)
			break;
		if (first == GRIB_OK)
			first = err;
		if (!r.sections || err == GRIB_ERR_MEMORY)
			break;
		/* What follows, or whatever comes next in a file cut in its middle. */
		at += length >= 8 && length <= size - at ? (size_t)length : 4;
	}
	if (err != GRIB_OK)
		return first != GRIB_OK ? first : err;

	if ((err = find_range(g)) != GRIB_OK)
	{
		grib_close(g);
		return err;
	}
	side = g->cols > g->rows ? g->cols : g->rows;
	g->step = (side + MAX_SIDE - 1) / MAX_SIDE;
	g->zoom = side < MIN_SIDE ? (MIN_SIDE + side - 1) / side : 1;
	g->width = ((g->cols - 1) / g->step + 1) * g->zoom;
	g->height = ((g->rows - 1) / g->step + 1) * g->zoom;
	*img = g;
	*width = g->width;
	*height = g->height;
	return GRIB_OK;
}

double grib_value(const GribImage *g, unsigned int col, unsigned int row)
{
	return g->values ? g->values[point_at(g, col, row)] : g->constant;
}

void grib_describe(const GribImage *g, unsigned int *cols, unsigned int *rows, char text[GRIB_TEXT])
{
	*cols = g->cols;
	*rows = g->rows;
	memcpy(text, g->about, GRIB_TEXT);
}

int grib_draw(GribImage *g, unsigned char *rgb)
{
	size_t stride = (size_t)g->width * 3;
	unsigned int x, y, k;

	for (y = 0; y < g->height; y += g->zoom)
	{
		unsigned char *line = rgb + stride * y, *p = line;
		for (x = 0; x < g->width; x += g->zoom)
		{
			static const unsigned char grey[3] = {MISSING_GREY, MISSING_GREY, MISSING_GREY};
			double v = grib_value(g, x / g->zoom * g->step, y / g->zoom * g->step);
			const unsigned char *colour = grey;
			if (!isnan(v))
			{
				/* halves, so that the difference of two values is always a number;
				 * a field that has one value only gets the middle of the map */
				double t = g->low < g->high ? (v / 2 - g->low / 2) / (g->high / 2 - g->low / 2) * 256 : 128;
				colour = viridis[!(t > 0) ? 0 : t >= 255 ? 255 : (int)t];
			}
			for (k = 0; k < g->zoom; k++, p += 3)
				memcpy(p, colour, 3);
		}
		for (k = 1; k < g->zoom; k++)
			memcpy(line + stride * k, line, stride);
	}
	return GRIB_OK;
}

void grib_close(GribImage *g)
{
	if (!g)
		return;
	free(g->values);
	free(g);
}
