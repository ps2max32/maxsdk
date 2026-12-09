#ifndef MX_OSD_H
#define MX_OSD_H

/* The OS's picture over whatever program is in front (kernel version 65,
   docs/mx-os-plan.md step 10): the shell's notices, a loading picture, without
   that program drawing them. The kernel offers a canvas and a window on it;
   what is shown, when, for how long and how it moves is the caller's (the
   shell's) to decide.

   - The canvas: the OS's MX_VRAM_OS_PAGES pages of GS memory (<mx/vram.h>,
     64 KiB) from MX_VRAM_OS_PAGE, which a program on libmxk never gets. The
     caller chooses how it reads them: a format (MX_GS_PSM_CT32: ABGR, alpha
     0x80 = 1.0 as the PCRTC reads it; MX_GS_PSM_CT16: A1 B5 G5 R5, its one
     alpha bit: a pixel shown or not) and a width in 64-pixel units (fbw,
     1-8): a pixel (x, y) is within it while x < fbw * 64 and fbw x
     ceil((y + 1) / ph) <= MX_VRAM_OS_PAGES, ph = 32 (CT32) or 64 (CT16)
     (CT32: 256 x 64 with fbw 4, 512 x 32 with fbw 8; CT16: 512 x 64, 256 x
     128). Several pictures fit side by side: the frames of an animation, a
     card and an icon.
   - mx_osd_load puts a picture into the canvas at (x, y). It goes to GS
     memory in the frame stream of the program in front, at its next frame
     (<mx/frame.h>; in beam racing in the frame's once record), so that
     program's drawing does not wait for it. The picture is the caller's, in
     pinned memory in one piece (mx_dma_alloc), read by DMA: keep it
     unchanged until mx_osd_loaded says it is there. A program without the
     frame pipeline (the debug screen, its own GS writes, a game loading)
     takes none: the load waits until one with it is in front, however long.
     One at a time: a second one while one is waiting gets 0 (try again
     after mx_osd_loaded). A load shows nothing by itself.
   - mx_osd_view sets the window: a rectangle of the canvas on read circuit
     1 of the PCRTC, at (x, y) in the mode's active area, each pixel sx VCK
     wide and sy display lines high, blended over the program's picture
     (circuit 2; until that program's first picture, over black) by each
     pixel's alpha or by one alpha for all of it (fades). Only display
     registers change, at once and without GS traffic: the window may be
     moved, faded or switched to another part of the canvas (an animation)
     as often as the caller wants, also from beside the program in front.
     The PCRTC repeats pixels (no filter): a scale keeps them sharp. sy
     counts display lines (frame lines when interlaced), whatever the
     program in front reads (SMODE2 FFMD is the program's and both
     circuits'): the kernel turns it into MAGV for each one, so the picture
     keeps its size; in an interlaced mode an even sy puts each line in both
     fields (no flicker on thin lines). A window that does not fit the area
     is moved into it. mx_osd_screen gives the mode.
   - The last process that called mx_osd_load or mx_osd_view owns them: at
     its end the window goes off and a waiting load is dropped. It gets
     MX_EVENT_PICTURE (<mx/proc.h>) when the program in front shows its
     first picture, after its start or after a change of front: until then
     the kernel keeps circuit 2 off (black), with the window over it.
   libmxk only: on libmx the calls return -1. */

#include <mx/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* a picture into the canvas */
struct mx_osd_image {
  const void *pixels; /* w x h, line after line, in psm */
  u16 w, h;           /* pixels; a line a multiple of 16 bytes: w a multiple of 4 (CT32), 8 (CT16) */
  u16 x, y;           /* where in the canvas */
  u8 psm;             /* the canvas's format: MX_GS_PSM_CT32 or MX_GS_PSM_CT16 */
  u8 fbw;             /* the canvas's width in 64 pixels (1-8) */
  u16 pad;
};
/* Its number (> 0); 0: a load is still waiting (try again later); -1: no
   kernel, outside the canvas, not pinned in one piece. */
int mx_osd_load(const struct mx_osd_image *im);
/* The number of the newest load that is in GS memory (its pixels free). */
u32 mx_osd_loaded(void);

/* the window */
enum { MX_OSD_ALPHA_PIXEL, MX_OSD_ALPHA_FIXED };
struct mx_osd_view {
  u8 on;        /* 0: off (the rest is not looked at) */
  u8 psm, fbw;  /* how it reads the canvas (as loaded) */
  u8 blend;     /* MX_OSD_ALPHA_PIXEL: each pixel's alpha; MX_OSD_ALPHA_FIXED: alp */
  u8 alp;       /* MX_OSD_ALPHA_FIXED: the alpha of all of it (0xFF = 1.0) */
  u8 sx;        /* VCK a pixel (1-16; the system picture's own: mx_screen's magh) */
  u8 sy;        /* display lines a line (1-8) */
  u8 pad;
  u16 cx, cy;   /* its top left in the canvas */
  u16 w, h;     /* in pixels, within the canvas */
  u16 x, y;     /* on the screen: VCK from the active area's left, display lines from its top */
};
/* 0, or -1 (no kernel, outside the canvas, a scale or format it does not take). */
int mx_osd_view(const struct mx_osd_view *v);

/* The mode on the screen now (the program in front's). */
struct mx_osd_screen {
  u16 vck_w;    /* the active area's width in VCK */
  u16 lines;    /* its height in display lines (frame lines when interlaced) */
  u8 interlace; /* 1: interlaced (even y and sy keep the fields' order) */
  u8 hz;        /* fields (progressive: frames) a second */
  u16 pad;
};
int mx_osd_screen(struct mx_osd_screen *s);

/* The kernel's side (<mx/kernel.h>): a load as libmxk passes it (the
   picture by its physical address), and its upload into GS memory
   (BITBLTBUF dbp page * 32, dbw fbw, psm; TRXPOS x, y) for libmxk's frame
   pipeline, number seq. */
struct mx_osd_k {
  u32 phys;
  u16 w, h, x, y;
  u8 psm, fbw, pad[2];
};
struct mx_osd_up {
  u32 phys, w, h, x, y, page, fbw, psm, seq;
};

#ifdef __cplusplus
}
#endif

#endif
