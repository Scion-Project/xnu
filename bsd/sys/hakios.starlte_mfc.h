/*
 * Galaxy S9 (STARLTE) Exynos video codec block, bsd/dev/starlte_mfc.c and starlte_mfc_dec.c (off unless
 * hakios_mfc_wanted()).
 */
#ifndef _SYS_HAKIOS_STARLTE_MFC_H_
#define _SYS_HAKIOS_STARLTE_MFC_H_

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stdint.h>

__BEGIN_DECLS

/*
 * The one switch (osfmk/vm/vm_resident.c): boot-arg mfc=1 on, mfc=0 off; absent: on when the boot line's sweetinject=
 * names the decoder library, /usr/lib/mfc27.dylib. With it go the device, the frames' pool and memory below 4 GB.
 */
bool hakios_mfc_wanted(void);

void starlte_mfc_init(void);            /* at boot, when wanted: a look that writes nothing, and /dev/hakios-mfc */

/* for bsd/dev/starlte_mfc_dec.c: the block over a firmware that runs. `sessions`: the part of the window a session may use. */
struct starlte_mfc_block {
	volatile uint8_t *regs;         /* the block's registers */
	uint8_t *window;                /* the window, mapped write-combined */
	uint64_t window_at, window_bytes;
	uint32_t sessions, sessions_bytes;
};
const struct starlte_mfc_block *starlte_mfc_start(void);       /* the block on, its firmware started: once, by the decoder; NULL: failed */
void starlte_mfc_decoder_init(void);                            /* the device, at boot */

/*
 * A client's IOSurface as a frame the block decodes into (iokit/Kernel/arm/SweetSurface.cpp): made with the property
 * HAKIOS_MFC_FRAME_KEY when hakios_mfc_wanted(), its memory one piece below 4 GB.
 */
#define HAKIOS_MFC_FRAME_KEY    "HakiosMFCFrame"
struct sweet_mfc_frame {
	void *hold;                     /* until sweet_mfc_frame_done() */
	uint8_t *memory;                /* the whole surface in the kernel's address space (cached: see starlte_mfc_dec.c) */
	uint32_t bytes;
	uint64_t y, uv;                 /* the planes, physical */
	uint32_t y_offset, uv_offset;   /* and in `memory` */
	uint32_t y_room, uv_room;       /* bytes from each plane's start that are the surface's */
	uint32_t y_stride, uv_stride;
	uint32_t width, height, format;
};
int sweet_mfc_frame(uint32_t surface, struct sweet_mfc_frame *frame);
void sweet_mfc_frame_written(void *hold);
void sweet_mfc_frame_done(void *hold);
void *sweet_mfc_test_memory(uint32_t bytes, uint8_t **memory, uint64_t *at);
void sweet_mfc_test_memory_free(void *handle);

/*
 * The frames' pool (hakios.mfc_session.h; kept in bsd/dev/starlte_mfc_dec.c): pieces of memory below 4 GB the surfaces'
 * driver takes when it starts (when hakios_mfc_wanted()), because minutes after boot the VM has no piece of a frame's size there.
 * The surfaces' driver holds its own lock around these.
 */
uint32_t starlte_mfc_pool_piece(uint32_t *pieces);      /* a piece's bytes, and how many pieces to ask for */
void starlte_mfc_pool_set(uint32_t pieces);             /* how many were had */
int starlte_mfc_pool_take(uint32_t bytes);              /* the piece for a frame, or -1 */
int starlte_mfc_pool_give(uint32_t piece, int still_mapped);    /* 0: it was no frame's */
uint32_t starlte_mfc_pool_free(void);

__END_DECLS

#endif /* _SYS_HAKIOS_STARLTE_MFC_H_ */
