/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / GRIB filter: weather fields of editions 1 and
 *  2, drawn as a colour map.
 *
 *  The reader (grib_draw.c) has no GPAC dependency, see grib_draw.h.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>

#include "grib_draw.h"
#include "tile_pipe.h"

#define GRIB_EXTENSIONS "grib2|grb2|grib|grb"

/* Fields in JPEG 2000 that are tried before giving up. */
#define MAX_LOST 64

typedef struct
{
	GF_FilterPid *ipid, *opid;
	TilePipe *pipe;    /* to the JPEG 2000 decoder and back */
	GribPacked packed;
	Bool asked;        /* packed.data is away */
	u32 nb_asked;
} GF_GribDecCtx;

/* Announced before the file is read, then corrected: the graph is resolved
 * from the size and the pixel format. */
#define DEFAULT_WIDTH 1024
#define DEFAULT_HEIGHT 512

static void gribdec_set_size(GF_FilterPid *opid, u32 width, u32 height)
{
	gf_filter_pid_set_property(opid, GF_PROP_PID_WIDTH, &PROP_UINT(width));
	gf_filter_pid_set_property(opid, GF_PROP_PID_HEIGHT, &PROP_UINT(height));
	gf_filter_pid_set_property(opid, GF_PROP_PID_STRIDE, &PROP_UINT(width * 3));
}

/* One field at a time: the next one is only read if this one is lost. */
static void gribdec_send(void *udta)
{
	GF_GribDecCtx *ctx = (GF_GribDecCtx *)udta;
	if (!ctx->packed.data)
		return;
	tile_pipe_send(ctx->pipe, GF_CODECID_J2K, 0, TILE_S32, ++ctx->nb_asked, ctx->packed.data, (u32)ctx->packed.size);
	tile_pipe_end(ctx->pipe);
	ctx->packed.data = NULL;
}

static GF_Err gribdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_GribDecCtx *ctx = (GF_GribDecCtx *)gf_filter_get_udta(filter);

	if (tile_pipe_configure(ctx->pipe, pid, is_remove))
		return GF_OK;
	if (is_remove)
	{
		if (pid != ctx->ipid)
			return GF_OK;
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	if (ctx->ipid && ctx->ipid != pid)
		return GF_REQUIRES_NEW_INSTANCE;

	ctx->ipid = pid;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);

	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);

	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_RGB));
	gribdec_set_size(ctx->opid, DEFAULT_WIDTH, DEFAULT_HEIGHT);
	if (!ctx->pipe)
	{
		GF_Err e;
		ctx->pipe = tile_pipe_new(filter, "gribpacked", gribdec_send, ctx, &e);
		return e;
	}

	return GF_OK;
}

static GF_Err gribdec_error(int err, const char *why)
{
	GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[GribDec] %s\n", why[0] ? why : (err == GRIB_ERR_MEMORY) ? "Not enough memory" : "Not a GRIB file of edition 1 or 2"));
	switch (err)
	{
	case GRIB_ERR_MEMORY:
		return GF_OUT_OF_MEM;
	case GRIB_ERR_BITSTREAM:
		return GF_NON_COMPLIANT_BITSTREAM;
	default:
		return GF_NOT_SUPPORTED;
	}
}

static GF_Err gribdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck, *dst_pck = NULL;
	GribImage *img = NULL;
	const u8 *data;
	u8 *output;
	u32 size;
	unsigned int width = 0, height = 0, cols, rows;
	char text[GRIB_TEXT];
	int err;
	GF_GribDecCtx *ctx = (GF_GribDecCtx *)gf_filter_get_udta(filter);

	if (!ctx->ipid)
		return GF_OK;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (!data)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_IO_ERR;
	}

	ctx->packed.samples = NULL;
	if (ctx->asked)
	{
		TilePixels p;
		TileState state = ctx->packed.data ? TILE_WAIT : tile_pipe_take(ctx->pipe, ctx->nb_asked, &p);
		if (state == TILE_WAIT)
			return GF_OK;
		ctx->asked = GF_FALSE;
		if (state == TILE_HERE && p.pixfmt == TILE_S32 && p.stride == p.width * 4)
		{
			ctx->packed.samples = (const int *)p.data;
			ctx->packed.count = (size_t)p.width * p.height;
		}
		else if (++ctx->packed.lost == MAX_LOST)
		{
			tile_pipe_drop(ctx->pipe);
			gf_filter_pid_drop_packet(ctx->ipid);
			gf_filter_pid_set_eos(ctx->opid);
			return gribdec_error(GRIB_ERR_BITSTREAM, "The fields in JPEG 2000 were not decoded");
		}
	}
	err = grib_open(data, size, &ctx->packed, &img, &width, &height, text);
	tile_pipe_drop(ctx->pipe);
	if (err == GRIB_WAIT)
	{
		ctx->asked = GF_TRUE;
		tile_pipe_wake(ctx->pipe);
		return GF_OK;
	}
	gf_filter_pid_drop_packet(ctx->ipid);
	if (err != GRIB_OK)
	{
		gf_filter_pid_set_eos(ctx->opid);
		return gribdec_error(err, text);
	}
	if (text[0])
	{
		GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[GribDec] A field was passed over: %s\n", text));
	}
	grib_describe(img, &cols, &rows, text);
	GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[GribDec] %s\n", text));

	gribdec_set_size(ctx->opid, width, height);
	dst_pck = gf_filter_pck_new_alloc(ctx->opid, width * height * 3, &output);
	if (!dst_pck)
	{
		grib_close(img);
		return GF_OUT_OF_MEM;
	}
	grib_draw(img, output);
	grib_close(img);

	gf_filter_pck_set_cts(dst_pck, 0);
	gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
	gf_filter_pck_send(dst_pck);

	gf_filter_pid_set_eos(ctx->opid);
	return GF_EOS;
}

/* Servers send these files with many types, of which few are known here, and
 * GPAC does not go by the extension once there is a type: the first bytes tell. */
static const char *gribdec_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	int res = grib_probe(data, size);
	if (res > 0)
	{
		*score = GF_FPROBE_SUPPORTED;
		return "application/x-grib";
	}
	if (res < 0)
	{
		*score = GF_FPROBE_EXT_MATCH;
		return GRIB_EXTENSIONS "|";
	}
	*score = GF_FPROBE_NOT_SUPPORTED;
	return NULL;
}

static GF_Err gribdec_initialize(GF_Filter *filter)
{
	tile_pipe_accept(filter);
	return GF_OK;
}

static void gribdec_finalize(GF_Filter *filter)
{
	tile_pipe_del(((GF_GribDecCtx *)gf_filter_get_udta(filter))->pipe);
}

static const GF_FilterCapability GribDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, GRIB_EXTENSIONS),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "application/x-grib|application/x-grib2|application/grib|application/grib2|application/wmo-grib|application/wmo-grib2|application/wmo-GRIB2"),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
		{0},
		TILE_CAPS_DECODED,
};

static const GF_FilterCapability GribPackedCaps[] =
	{
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_J2K),
};

GF_FilterRegister GribPackedRegister = {
	.name = "gribpacked",
	GF_FS_SET_DESCRIPTION("Packed fields of a GRIB file")
		GF_FS_SET_HELP("This filter is loaded by gribdec, and sends the fields packed in JPEG 2000 to the decoder of that format.")
			.flags = GF_FS_REG_EXPLICIT_ONLY,
	.private_size = sizeof(TileSourceCtx),
	SETCAPS(GribPackedCaps),
	.process = tile_source_process,
	.finalize = tile_source_finalize,
};

GF_FilterRegister GribDecoderRegister = {
	.name = "gribdec",
	GF_FS_SET_DESCRIPTION("GRIB weather field viewer")
		GF_FS_SET_HELP("This filter draws the first weather field of a GRIB file, edition 1 or 2 (.grib2, .grb2, .grib, .grb), through the viridis colour map, north up on a latitude and longitude grid and along the axes of the grid on a projected one. The colours go from the 2nd to the 98th percentile of the values; missing values are grey.")
			.private_size = sizeof(GF_GribDecCtx),
	SETCAPS(GribDecCaps),
	.configure_pid = gribdec_configure_pid,
	.process = gribdec_process,
	.initialize = gribdec_initialize,
	.finalize = gribdec_finalize,
	.probe_data = gribdec_probe_data,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE gribdec_register(GF_FilterSession *session)
{
	return &GribDecoderRegister;
}

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE gribpacked_register(GF_FilterSession *session)
{
	return &GribPackedRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_gribdec(void) {
	gf_filter_auto_register("gribdec", gribdec_register);
	gf_filter_auto_register("gribpacked", gribpacked_register);
}
