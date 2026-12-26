/*
 *  Reader of GRIB weather fields, editions 1 and 2, drawn as one RGB picture:
 *  the first field that can be decoded, through the viridis colour map.
 *
 *  Written from the WMO Manual on Codes (FM 92 GRIB). No GPAC nor emscripten
 *  dependency - zlib and libaec only - so that it can be compiled
 *  natively and its values compared with those of another reader.
 */

#ifndef _GRIB_DRAW_H_
#define _GRIB_DRAW_H_

#include <stddef.h>

typedef struct GribImage GribImage;

#define GRIB_OK                 0
#define GRIB_WAIT               1   /* a JPEG 2000 picture is to be decoded first */
#define GRIB_ERR_MEMORY        -1
#define GRIB_ERR_BITSTREAM     -2   /* truncated or damaged */
#define GRIB_ERR_NOT_GRIB      -3   /* no message of edition 1 or 2 */
#define GRIB_ERR_UNSUPPORTED   -4   /* a grid or a packing that is not read */

/* What grib_open() says, one line without its end. */
#define GRIB_TEXT 200

/* The fields packed in JPEG 2000 are decoded elsewhere, one component of 32-bit
 * samples. When grib_open() meets one, it says so (GRIB_WAIT, data and size); it is
 * then called again with the samples, or with one more field lost. */
typedef struct
{
	const unsigned char *data; /* the codestream asked for */
	size_t size;
	unsigned int lost;         /* fields that could not be decoded, in the order they were asked for */
	const int *samples;        /* of the first after them, NULL when not there yet */
	size_t count;
} GribPacked;

/* Tells from the first bytes of a file if it is GRIB: 1 if so, 0 if not, -1 if
 * they are too few to say. */
int grib_probe(const unsigned char *data, size_t size);

/* Decodes the first field that can be. On success *img is set, and so is the
 * size of the picture grib_draw() makes. data is not used afterwards.
 * refused receives why the first field that was passed over was (a template that
 * is not read, damaged data), or an empty string: the caller tells it, whether
 * another field was found or not. */
int grib_open(const unsigned char *data, size_t size, GribPacked *packed, GribImage **img,
              unsigned int *width, unsigned int *height, char refused[GRIB_TEXT]);

/* Draws into rgb, width * height * 3 bytes, top row first. */
int grib_draw(GribImage *img, unsigned char *rgb);

/* The field itself, for a comparison with other readers: its size, a sentence
 * that names its grid and packing, and the value at a column and a row of the
 * picture before any change of size; NaN when it is missing. */
void grib_describe(const GribImage *img, unsigned int *cols, unsigned int *rows, char text[GRIB_TEXT]);
double grib_value(const GribImage *img, unsigned int col, unsigned int row);

void grib_close(GribImage *img);

#endif
