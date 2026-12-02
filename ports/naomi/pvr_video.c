/**
 *    Name:        pvr_video.c
 *    Description: the frame on the NAOMI's PowerVR2 (CLX2): the scene's images (s32/video_scene.h) as textures in
 *                 video memory, its quads as punch-through polygons, 320 x 224 doubled to 640 x 448 in a 640 x 480
 *                 screen (KallistiOS's pvr)
 *    Created:     13-11-2026
 *
 *    license:BSD-3-Clause
 *    Images are ARGB1555 textures, not twiddled (the CPU writes their texels as they change: a tile, a row of the
 *    bitmap, a sprite). Bit 15 is the punch-through's alpha: the pens that are not drawn. Depth is the mixer's
 *    priority (higher in front, compared GEQUAL); the background, untextured quads, the backdrop's colour.
 *    Colour offsets: the vertex colour modulates the texels, the offset colour adds.
 *    The quads that blend (the text over the sprites, the sprites' shadows) go in the translucent list, their
 *    weight as the vertices' alpha. A fade's subtraction (the scene's 'subtract') is three translucent quads over
 *    the whole screen after everything else: 1 - d, plus the amount (the blend saturates), 1 - d again.
 */
#include <kos.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <arch/timer.h>

#include "s32/video_scene.h"
#include "pvr_video.h"

#include <stdio.h>
#include <string.h>

#define IMAGES 4096    /* handles: up to 2048 sprite slots with a shadow each, the pages and the bitmap */
#define TOP    16          /* (480 - 448) / 2 */

static struct
{
	pvr_ptr_t base[IMAGES];
	int width[IMAGES], height[IMAGES];
	bool pens[IMAGES];        /* 4-bit pens, twiddled (paletted textures take no other order), coloured by the PVR's palette */
	size_t free_at_start;
	int images, failed;
} pvr_images;

/* ---- video memory for the images: a buddy allocator over 1 MB arenas ----
 * Every image is a power of two in width and height, so in bytes too. KallistiOS's pvr_mem (a general malloc) got
 * fragmented in a minute of play: with 2-3 MB free, a 128 KB sprite or a 256 KB page found no hole, and the scene
 * let one sprite image go after another (each one drawn again later: 2 million texels a second, 30 frames/s). A
 * buddy allocator joins every freed block with its twin, so a run of frees always leaves whole blocks. The free
 * lists live in the free blocks themselves (two words at their start, in video memory); a byte a 128-byte unit
 * says what starts there (bit 7 a used block, the low bits its order). */
#define ARENA_ORDER 20                        /* 1 MB */
#define UNIT_ORDER  7                         /* 128 bytes: an 8 x 8 image */
#define ORDERS      (ARENA_ORDER - UNIT_ORDER + 1)
#define UNITS       (1 << (ARENA_ORDER - UNIT_ORDER))
#define ARENAS      16
#define NONE        0xffffffffu

static struct
{
	uint8_t *base[ARENAS];                    /* (pvr_ptr_t) */
	int count;
	uint32_t head[ARENAS][ORDERS];            /* the first free block of each order, a unit, or NONE */
	uint8_t tag[ARENAS][UNITS];               /* 0 nothing starts here; 0x40 | order a free block; 0x80 | order a used one */
	size_t free_bytes;
} buddy;

static volatile uint32_t *block_words(int arena, uint32_t unit)
{
	return (volatile uint32_t *)(buddy.base[arena] + ((size_t)unit << UNIT_ORDER));
}

static void free_push(int arena, uint32_t unit, int order)
{
	volatile uint32_t *words = block_words(arena, unit);
	const uint32_t head = buddy.head[arena][order - UNIT_ORDER];

	words[0] = head;      /* next */
	words[1] = NONE;      /* previous */
	if (head != NONE)
		block_words(arena, head)[1] = unit;
	buddy.head[arena][order - UNIT_ORDER] = unit;
	buddy.tag[arena][unit] = (uint8_t)(0x40 | order);
}

static void free_remove(int arena, uint32_t unit, int order)
{
	volatile uint32_t *words = block_words(arena, unit);
	const uint32_t next = words[0], previous = words[1];

	if (previous != NONE)
		block_words(arena, previous)[0] = next;
	else
		buddy.head[arena][order - UNIT_ORDER] = next;
	if (next != NONE)
		block_words(arena, next)[1] = previous;
	buddy.tag[arena][unit] = 0;
}

static void buddy_start(void)
{
	memset(buddy.head, 0xff, sizeof(buddy.head));
	/* as many arenas as fit, leaving KallistiOS 512 KB of its own */
	while (buddy.count < ARENAS && pvr_mem_available() >= ((size_t)1 << ARENA_ORDER) + (512 << 10))
	{
		uint8_t *base = (uint8_t *)pvr_mem_malloc((size_t)1 << ARENA_ORDER);

		if (!base)
			break;
		buddy.base[buddy.count] = base;
		free_push(buddy.count, 0, ARENA_ORDER);
		buddy.count++;
		buddy.free_bytes += (size_t)1 << ARENA_ORDER;
	}
}

static pvr_ptr_t buddy_alloc(size_t bytes)
{
	int order = UNIT_ORDER;

	while (((size_t)1 << order) < bytes)
		order++;
	if (order > ARENA_ORDER)
		return NULL;
	for (int arena = 0; arena < buddy.count; arena++)
		for (int k = order; k <= ARENA_ORDER; k++)
		{
			const uint32_t unit = buddy.head[arena][k - UNIT_ORDER];

			if (unit == NONE)
				continue;
			free_remove(arena, unit, k);
			while (k > order)
			{
				k--;
				free_push(arena, unit + (1u << (k - UNIT_ORDER)), k);
			}
			buddy.tag[arena][unit] = (uint8_t)(0x80 | order);
			buddy.free_bytes -= (size_t)1 << order;
			return (pvr_ptr_t)(buddy.base[arena] + ((size_t)unit << UNIT_ORDER));
		}
	return NULL;
}

static void buddy_free(pvr_ptr_t pointer)
{
	const uint8_t *at = (const uint8_t *)pointer;

	for (int arena = 0; arena < buddy.count; arena++)
		if (at >= buddy.base[arena] && at < buddy.base[arena] + ((size_t)1 << ARENA_ORDER))
		{
			uint32_t unit = (uint32_t)((size_t)(at - buddy.base[arena]) >> UNIT_ORDER);
			int order = buddy.tag[arena][unit] & 0x3f;

			buddy.tag[arena][unit] = 0;
			buddy.free_bytes += (size_t)1 << order;
			while (order < ARENA_ORDER)
			{
				const uint32_t twin = unit ^ (1u << (order - UNIT_ORDER));

				if (buddy.tag[arena][twin] != (uint8_t)(0x40 | order))
					break;
				free_remove(arena, twin, order);
				unit &= ~(1u << (order - UNIT_ORDER));
				order++;
			}
			free_push(arena, unit, order);
			return;
		}
}

static int image_create(void *context, int width, int height)
{
	(void)context;
	for (int image = 1; image < IMAGES; image++)
		if (!pvr_images.base[image])
		{
			pvr_ptr_t base = buddy_alloc((size_t)width * (size_t)height * 2);

			if (!base)
			{
				pvr_images.failed++;
				return 0;
			}
			pvr_images.base[image] = base;
			pvr_images.width[image] = width;
			pvr_images.height[image] = height;
			pvr_images.images++;
			return image;
		}
	return 0;
}

static int image_create_pens(void *context, int width, int height)
{
	(void)context;
	for (int image = 1; image < IMAGES; image++)
		if (!pvr_images.base[image])
		{
			pvr_ptr_t base = buddy_alloc((size_t)width * (size_t)height / 2);

			if (!base)
			{
				pvr_images.failed++;
				return 0;
			}
			pvr_images.base[image] = base;
			pvr_images.width[image] = width;
			pvr_images.height[image] = height;
			pvr_images.pens[image] = true;
			pvr_images.images++;
			return image;
		}
	return 0;
}

/* A twiddled index's bits: x's and y's interleaved, y's lowest (KallistiOS's TWIDOUT) */
static uint32_t spread(uint32_t value)
{
	value &= 0x3ff;
	value = (value | value << 8) & 0x00ff00ffu;
	value = (value | value << 4) & 0x0f0f0f0fu;
	value = (value | value << 2) & 0x33333333u;
	value = (value | value << 1) & 0x55555555u;
	return value;
}

/* The pens, a byte each, twiddled two to a byte (the even texel in the low nibble), 32 bits at a time: a texture
   longer one way than the other is squares of the shorter side one after the other */
static void image_write_pens(void *context, int image, int width, int height, const uint8_t *pens)
{
	static uint32_t twiddled[512 * 256 / 8];
	const int side = width < height ? width : height, mask = side - 1;
	uint8_t *bytes = (uint8_t *)twiddled;
	volatile uint32_t *out = (volatile uint32_t *)pvr_images.base[image];

	(void)context;
	memset(twiddled, 0, (size_t)width * (size_t)height / 2);
	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++)
		{
			const uint8_t pen = pens[y * width + x];

			if (pen)
			{
				const uint32_t texel = (spread((uint32_t)(y & mask)) | spread((uint32_t)(x & mask)) << 1)
					+ (uint32_t)(x / side + y / side) * (uint32_t)side * (uint32_t)side;

				bytes[texel >> 1] |= (uint8_t)(pen << ((texel & 1) * 4));
			}
		}
	if (((uintptr_t)out & 31) == 0)
		sq_cpy((void *)out, twiddled, (size_t)width * (size_t)height / 2);    /* (8 x 8 at least: 32 bytes) */
	else
		for (int index = 0; index < width * height / 8; index++)
			out[index] = twiddled[index];
}

/* Pens into a rectangle of an image of pens (the tile store), a 16 x 16 block at a time: in the twiddled order a
   block is 128 bytes in a row, one burst of the store queues each 32 */
static void image_write_pens_rect(void *context, int image, int x, int y, int width, int height, const uint8_t *pens,
	int stride)
{
	static uint32_t block[32] __attribute__((aligned(32)));
	static uint8_t twiddled[256];    /* a 16 x 16 block's texel (row * 16 + column): its place in the twiddled order */
	static bool ready;
	const int image_width = pvr_images.width[image], image_height = pvr_images.height[image];
	const int side = image_width < image_height ? image_width : image_height, mask = side - 1;
	uint8_t *const bytes = (uint8_t *)block;

	(void)context;
	if (!ready)
	{
		for (int index = 0; index < 256; index++)
			twiddled[index] = (uint8_t)(spread((uint32_t)(index >> 4)) | spread((uint32_t)(index & 15)) << 1);
		ready = true;
	}
	for (int top = y; top < y + height; top += 16)
		for (int left = x; left < x + width; left += 16)
		{
			const uint32_t first = (spread((uint32_t)(top & mask)) | spread((uint32_t)(left & mask)) << 1)
				+ (uint32_t)(left / side + top / side) * (uint32_t)side * (uint32_t)side;
			const uint8_t *in = &pens[(size_t)(top - y) * (size_t)stride + (size_t)(left - x)];

			memset(block, 0, sizeof(block));
			for (int row = 0; row < 16; row++)
				for (int column = 0; column < 16; column++)
				{
					const uint32_t texel = twiddled[row * 16 + column];

					bytes[texel >> 1] |= (uint8_t)((in[row * stride + column] & 15) << ((texel & 1) * 4));
				}
			sq_cpy((uint8_t *)pvr_images.base[image] + first / 2, block, sizeof(block));
		}
}

static void image_free(void *context, int image)
{
	(void)context;
	if (image > 0 && image < IMAGES && pvr_images.base[image])
	{
		buddy_free(pvr_images.base[image]);
		pvr_images.base[image] = NULL;
		pvr_images.pens[image] = false;
		pvr_images.images--;
	}
}

/* Texels into video memory: by the store queues, 32 bytes a burst, where the rows are whole bursts (a tile's
   row of 16 texels, most sprites' rows), else 32 bits at a time (it takes no byte writes; x and width are even).
   One write at a time to video memory waits for the bus each time; a burst costs about as much as one */
static void image_write(void *context, int image, int x, int y, int width, int height, const uint16_t *pixels, int stride)
{
	uint16_t *const base = (uint16_t *)pvr_images.base[image];
	const size_t image_width = (size_t)pvr_images.width[image];

	(void)context;
	if (((x | width) & 15) == 0 && ((uintptr_t)base & 31) == 0 && (image_width & 15) == 0)
	{
		sq_lock(base);
		for (int row = 0; row < height; row++)
		{
			uint32_t *queue = SQ_MASK_DEST(base + (size_t)(y + row) * image_width + (size_t)x);
			const uint16_t *in = &pixels[(size_t)row * (size_t)stride];

			for (int column = 0; column < width; column += 16, in += 16, queue += 8)
			{
				for (int word = 0; word < 8; word++)
					queue[word] = (uint32_t)in[2 * word] | (uint32_t)in[2 * word + 1] << 16;
				sq_flush(queue);
			}
		}
		sq_wait();
		sq_unlock();
		return;
	}
	for (int row = 0; row < height; row++)
	{
		volatile uint32_t *out = (volatile uint32_t *)(base + (size_t)(y + row) * image_width + (size_t)x);
		const uint16_t *in = &pixels[(size_t)row * (size_t)stride];

		for (int column = 0; column < width; column += 2)
			*out++ = (uint32_t)in[column] | (uint32_t)in[column + 1] << 16;
	}
}

static const s32_scene_backend backend = { NULL, image_create, image_free, image_write, image_create_pens,
	image_write_pens, image_write_pens_rect };

/* A quad's texture format: ARGB1555 as it lies, or pens through one of the palette RAM's 64 banks of 16 */
static uint32_t texture_format(const s32_scene_quad *quad)
{
	if (pvr_images.pens[quad->image])
		return PVR_TXRFMT_PAL4BPP | PVR_TXRFMT_4BPP_PAL(quad->palette < 0 ? 0 : quad->palette);
	return PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED;
}

void pvr_video_start(void)
{
	pvr_init_params_t params = {
		/* opaque, opaque modifiers, translucent, translucent modifiers, punch-through */
		.opb_sizes = { PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
		.vertex_buf_size = 1024 * 1024,    /* (the tile store's quads: up to some 1000 a frame) */
		.opb_overflow_count = 3,
	};

	pvr_init(&params);
	pvr_set_bg_color(0, 0, 0);
	pvr_set_pal_format(PVR_PAL_ARGB1555);
	pvr_images.free_at_start = pvr_mem_available();
	buddy_start();
	printf("NAOMI: PowerVR2 on, %lu bytes of video memory, %d MB of it for the images\n",
		(unsigned long)pvr_images.free_at_start, buddy.count);
	s32_scene_start(&backend, true);
}

/* A header, straight to the tile accelerator through the store queues (direct rendering) */
static void send_header(const pvr_poly_hdr_t *header)
{
	uint32_t *out = (uint32_t *)pvr_dr_target();
	const uint32_t *in = (const uint32_t *)header;

	for (int index = 0; index < 8; index++)
		out[index] = in[index];
	pvr_dr_commit(out);
}

static void send_vertex(uint32_t flags, float x, float y, float z, float u, float v, uint32_t argb, uint32_t oargb)
{
	pvr_vertex_t *vertex = (pvr_vertex_t *)pvr_dr_target();

	vertex->flags = flags;
	vertex->x = x;
	vertex->y = y;
	vertex->z = z;
	vertex->u = u;
	vertex->v = v;
	vertex->argb = argb;
	vertex->oargb = oargb;
	pvr_dr_commit(vertex);
}

/* One quad as a strip of four vertices, 320 x 224 to the screen's 640 x 448 */
static void quad_vertices(const s32_scene_quad *quad, float width, float height)
{
	const float x0 = quad->x0 * 2, x1 = quad->x1 * 2, y0 = quad->y0 * 2 + TOP, y1 = quad->y1 * 2 + TOP;
	const float u0 = quad->u0 / width, u1 = quad->u1 / width, v0 = quad->v0 / height, v1 = quad->v1 / height;
	const uint32_t argb = (quad->weight >= 8 ? 0xff000000u : (uint32_t)(quad->weight * 255 / 8) << 24) | quad->modulate;

	send_vertex(PVR_CMD_VERTEX, x0, y1, quad->z, u0, v1, argb, quad->add);
	send_vertex(PVR_CMD_VERTEX, x0, y0, quad->z, u0, v0, argb, quad->add);
	send_vertex(PVR_CMD_VERTEX, x1, y1, quad->z, u1, v1, argb, quad->add);
	send_vertex(PVR_CMD_VERTEX_EOL, x1, y0, quad->z, u1, v0, argb, quad->add);
}

void pvr_video_frame(pvr_video_stats *stats)
{
	const uint64_t start = timer_us_gettime64();
	const s32_scene_frame *frame = s32_scene_build();
	const uint64_t built = timer_us_gettime64();
	uint64_t ready;
	pvr_poly_cxt_t context;
	pvr_poly_hdr_t header;
	int last_image = -1, last_palette = -2;
	bool last_add = false;
	static uint16_t order[4096];
	int ordered;

	if (stats)
	{
		stats->quads = frame->count;
		stats->images_drawn = frame->images_drawn;
		stats->texels_drawn = frame->texels_drawn;
		stats->missing = frame->missing;
		stats->images = pvr_images.images;
		stats->failed = pvr_images.failed;
		stats->video_memory_free = (uint32_t)buddy.free_bytes;    /* (of the images' arenas) */
	}
	pvr_wait_ready();
	ready = timer_us_gettime64();
	static uint32_t stats_frames;

	if (stats && ++stats_frames % 30 == 0)
	{
		pvr_stats_t pvr;
		float pt = 0, tr = 0;

		stats->pt_quads = stats->tr_quads = 0;
		for (int index = 0; index < frame->count; index++)
		{
			const s32_scene_quad *quad = &frame->quads[index];
			const float area = (quad->x1 - quad->x0) * (quad->y1 - quad->y0);

			if (!quad->image)
				continue;
			if (quad->weight >= 8)
				stats->pt_quads++, pt += area < 0 ? -area : area;
			else
				stats->tr_quads++, tr += area < 0 ? -area : area;
		}
		stats->pt_pixels = (uint32_t)pt;
		stats->tr_pixels = (uint32_t)tr + (frame->subtract ? 3u * 320 * 224 : 0);
		stats->render_us = pvr_get_stats(&pvr) == 0 ? (uint32_t)(pvr.rnd_last_time / 1000) : 0;
	}
	/* the frame's palettes, now that the last frame's render (which read the old ones) is over */
	for (int bank = 0; bank < frame->palette_count; bank++)
		for (int pen = 0; pen < 16; pen++)
			pvr_set_pal_entry((uint32_t)(bank * 16 + pen), frame->palettes[bank][pen]);
	pvr_scene_begin();

	/* the plain colours (the backdrop) in the opaque list, the textured quads punch-through */
	pvr_list_begin(PVR_LIST_OP_POLY);
	pvr_poly_cxt_col(&context, PVR_LIST_OP_POLY);
	context.depth.comparison = PVR_DEPTHCMP_GEQUAL;
	pvr_poly_compile(&header, &context);
	send_header(&header);
	for (int index = 0; index < frame->count; index++)
	{
		const s32_scene_quad *quad = &frame->quads[index];
		s32_scene_quad plain;
		const uint16_t c = quad->colour;
		const uint32_t red = (uint32_t)(c >> 10 & 31) * 255 / 31, green = (uint32_t)(c >> 5 & 31) * 255 / 31,
			blue = (uint32_t)(c & 31) * 255 / 31;

		if (quad->image)
			continue;
		/* (the colour itself times the modulate, plus the add, worked out here) */
		plain = *quad;
		plain.modulate = 0;
		for (int shift = 0; shift <= 16; shift += 8)
		{
			const uint32_t value = (shift == 16 ? red : shift == 8 ? green : blue) * (quad->modulate >> shift & 255) / 255
				+ (quad->add >> shift & 255);

			plain.modulate |= (value > 255 ? 255 : value) << shift;
		}
		plain.add = 0;
		quad_vertices(&plain, 1, 1);
	}
	pvr_list_finish();

	/* textured quads by image and palette, so that a header is sent once an image and palette (and offset colour):
	   the order does not matter, depth decides (quads of a layer do not overlap; sprites have depths of their own).
	   By palette first, then by image keeping that order (the tile store's quads take many palettes) */
	{
		static uint16_t count[IMAGES + 1], by_palette[4096];
		uint16_t palettes[S32_SCENE_PALETTES + 2];
		int at = 0;

		memset(palettes, 0, sizeof(palettes));
		for (int index = 0; index < frame->count; index++)
			palettes[frame->quads[index].palette + 2]++;
		for (int palette = 1; palette < S32_SCENE_PALETTES + 2; palette++)
			palettes[palette] = (uint16_t)(palettes[palette] + palettes[palette - 1]);
		for (int index = 0; index < frame->count; index++)
			by_palette[palettes[frame->quads[index].palette + 1]++] = (uint16_t)index;
		memset(count, 0, sizeof(count));
		for (int index = 0; index < frame->count; index++)
			if (frame->quads[index].image)
				count[frame->quads[index].image]++;
		for (int image = 0; image <= IMAGES; image++)
		{
			const int many = count[image];

			count[image] = (uint16_t)at;
			at += many;
		}
		for (int place = 0; place < frame->count; place++)
		{
			const int index = by_palette[place];

			if (frame->quads[index].image)
				order[count[frame->quads[index].image]++] = (uint16_t)index;
		}
		ordered = at;
	}
	pvr_list_begin(PVR_LIST_PT_POLY);
	for (int place = 0; place < ordered; place++)
	{
		const s32_scene_quad *quad = &frame->quads[order[place]];
		const bool add = quad->add != 0;

		if (!quad->image || !pvr_images.base[quad->image] || quad->weight < 8)
			continue;
		if (quad->image != last_image || add != last_add || quad->palette != last_palette)
		{
			pvr_poly_cxt_txr(&context, PVR_LIST_PT_POLY, texture_format(quad),
				pvr_images.width[quad->image], pvr_images.height[quad->image], pvr_images.base[quad->image],
				PVR_FILTER_NONE);
			context.depth.comparison = PVR_DEPTHCMP_GEQUAL;
			context.txr.env = PVR_TXRENV_MODULATE;
			context.gen.specular = add;
			pvr_poly_compile(&header, &context);
			send_header(&header);
			last_image = quad->image;
			last_add = add;
			last_palette = quad->palette;
		}
		quad_vertices(quad, (float)pvr_images.width[quad->image], (float)pvr_images.height[quad->image]);
	}
	pvr_list_finish();

	/* the quads that blend, then the fade */
	pvr_list_begin(PVR_LIST_TR_POLY);
	last_image = -1;
	last_palette = -2;
	for (int place = 0; place < ordered; place++)
	{
		const s32_scene_quad *quad = &frame->quads[order[place]];

		if (!quad->image || !pvr_images.base[quad->image] || quad->weight >= 8)
			continue;
		if (quad->image != last_image || quad->palette != last_palette)
		{
			pvr_poly_cxt_txr(&context, PVR_LIST_TR_POLY, texture_format(quad),
				pvr_images.width[quad->image], pvr_images.height[quad->image], pvr_images.base[quad->image],
				PVR_FILTER_NONE);
			context.depth.comparison = PVR_DEPTHCMP_GEQUAL;
			context.depth.write = false;
			context.txr.env = PVR_TXRENV_MODULATEALPHA;
			context.gen.specular = true;
			pvr_poly_compile(&header, &context);
			send_header(&header);
			last_image = quad->image;
			last_palette = quad->palette;
		}
		quad_vertices(quad, (float)pvr_images.width[quad->image], (float)pvr_images.height[quad->image]);
	}
	if (frame->subtract)
	{
		static const struct { pvr_blend_mode_t src, dst; } passes[3] = {
			{ PVR_BLEND_INVDESTCOLOR, PVR_BLEND_ZERO }, { PVR_BLEND_ONE, PVR_BLEND_ONE }, { PVR_BLEND_INVDESTCOLOR, PVR_BLEND_ZERO }
		};

		for (int pass = 0; pass < 3; pass++)
		{
			s32_scene_quad whole;

			memset(&whole, 0, sizeof(whole));
			whole.x1 = 320;
			whole.y1 = 224;
			whole.z = 1000.0f + (float)pass;    /* (in front of everything, in this order: autosort) */
			whole.weight = 8;
			whole.modulate = pass == 1 ? frame->subtract : 0xffffff;
			pvr_poly_cxt_col(&context, PVR_LIST_TR_POLY);
			context.depth.comparison = PVR_DEPTHCMP_ALWAYS;
			context.depth.write = false;
			context.blend.src = passes[pass].src;
			context.blend.dst = passes[pass].dst;
			pvr_poly_compile(&header, &context);
			send_header(&header);
			quad_vertices(&whole, 1, 1);
		}
	}
	pvr_list_finish();
	pvr_scene_finish();
	if (stats)
	{
		stats->build_us = (uint32_t)(built - start);
		stats->wait_us = (uint32_t)(ready - built);
		stats->submit_us = (uint32_t)(timer_us_gettime64() - ready);
	}
}
