/* MIDI music (mx/midi.h): the calls. mxsnd plays it on the IOP
   (iop/sound/mxsnd/src/midi.c); here are the bank's samples in SPU RAM, the
   hand-over of the tables and songs, and both again after another program.

   The bank stays in EE memory; what goes to SPU RAM and the IOP is a bank of
   the song's own: the presets its channels play with the zones of the keys
   they strike, and those zones' samples (a General MIDI bank is about all of
   SPU RAM, a song's part of it a fraction, which leaves room for the
   program's samples). */

#include <mx/mem.h>
#include <mx/midi.h>
#include <mx/snd.h>
#include <mx/string.h>
#include <mxsnd.h>

void mx__snd_music(int on);
int mx__snd_music_data(int what, const void *data, u32 bytes, u32 spu);
int mx__snd_music_mine(void);
int mx__snd_music_cmd(int op, u32 value, u32 *at);
int mx__snd_music_status(u32 at, int *done);

/* the bank's layout (tools/sf2bank.c, little endian): the head, the tables up
   to data, then adpcm bytes of SPU ADPCM */
struct head {
  u32 magic, version, nsamples, npresets, nzones, adpcm, data, pad;
};
struct sample {
  u32 offset, size, rate, loop;
};
struct preset {
  u16 bank, program, zone, nzones;
};
struct zone {
  u8 keylo, keyhi, vello, velhi;
  u16 sample;
  u8 root, excl;
  s16 tune, scale, pan;
  u16 atten, adsr1, adsr2;
};
#define MAGIC 0x4D47584Du /* "MXGM" */

static const struct head *full; /* the program's bank */
static struct head *bank;       /* the song's, in SPU RAM and on the IOP */
static struct mx_snd_sample whole;
static const void *song; /* while it plays */
static u32 song_size, at;
static int have_song, loops, paused, volume = 256, wanted;

#define SAMPLES(h) ((struct sample *)((u8 *)(h) + sizeof(struct head)))
#define PRESETS(h) ((struct preset *)(SAMPLES(h) + (h)->nsamples))
#define ZONES(h) ((struct zone *)(PRESETS(h) + (h)->npresets))

/* the preset mxsnd plays a program with (its midi.c's preset()) */
static int preset_of(const struct head *h, int b, int program) {
  const struct preset *p = PRESETS(h);
  int any = -1;
  for (u32 i = 0; i < h->npresets; i++)
    if (p[i].bank == b) {
      if (p[i].program == program)
        return (int)i;
      if (any < 0 || p[i].program == 0)
        any = (int)i;
    }
  return any >= 0 ? any : h->npresets ? 0 : -1;
}

/* ---- what a song plays -------------------------------------------------------- */

/* keys[d][program]: the keys struck with it, d 1 on the drums' channel (bank
   128); 128 bits each */
static u32 keys[2][128][4];

struct rd {
  const u8 *p, *e;
};
static int rd_byte(struct rd *r) { return r->p < r->e ? *r->p++ : -1; }
static u32 rd_vlq(struct rd *r) {
  u32 v = 0;
  for (int i = 0; i < 4; i++) {
    int b = rd_byte(r);
    if (b < 0)
      break;
    v = v << 7 | (u32)(b & 127);
    if (b < 128)
      break;
  }
  return v;
}
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

/* every track in its order: the program of each channel (0 until one is
   set; program changes and EMIDI's 112, of every card's tracks) at each
   note. 0, < 0: not a standard MIDI file */
static int song_keys(const u8 *smf, u32 size) {
  memset(keys, 0, sizeof keys);
  if (size < 14 || memcmp(smf, "MThd", 4) || be32(smf + 4) < 6)
    return -1;
  u32 o = 8 + be32(smf + 4);
  while (o + 8 <= size) {
    u32 len = be32(smf + o + 4);
    const u8 *t = smf + o + 8;
    o += 8 + len;
    if (o > size || o < len)
      return -1;
    if (memcmp(t - 8, "MTrk", 4))
      continue;
    struct rd r = {t, t + len};
    int running = 0;
    u8 prog[16];
    memset(prog, 0, sizeof prog);
    while (r.p < r.e) {
      rd_vlq(&r);
      int s = rd_byte(&r);
      if (s < 0)
        break;
      if (s < 0x80) {
        if (!running)
          break;
        r.p--, s = running;
      }
      if (s == 0xFF) {
        rd_byte(&r);
        u32 n = rd_vlq(&r);
        r.p += n < (u32)(r.e - r.p) ? n : (u32)(r.e - r.p);
        continue;
      }
      if (s == 0xF0 || s == 0xF7) {
        u32 n = rd_vlq(&r);
        r.p += n < (u32)(r.e - r.p) ? n : (u32)(r.e - r.p);
        continue;
      }
      if (s >= 0xF0)
        continue;
      running = s;
      int ch = s & 15, d1 = rd_byte(&r), d2 = 0;
      if ((s & 0xE0) != 0xC0)
        d2 = rd_byte(&r);
      if (d1 < 0 || d2 < 0)
        break;
      switch (s & 0xF0) {
      case 0x90:
        if (d2)
          keys[ch == 9][prog[ch]][(d1 & 127) >> 5] |= 1u << (d1 & 31);
        break;
      case 0xC0:
        prog[ch] = (u8)(d1 & 127);
        break;
      case 0xB0:
        if (d1 == 112)
          prog[ch] = (u8)(d2 & 127);
        break;
      }
    }
  }
  return 0;
}

static int zone_struck(const struct zone *z, const u32 *k) {
  for (int key = z->keylo; key <= z->keyhi && key < 128; key++)
    if (k[key >> 5] >> (key & 31) & 1)
      return 1;
  return 0;
}

/* the song's bank from the program's: for each program it plays, a preset
   of that program with the zones of the keys struck with it of the preset
   mxsnd would take (a preset that plays several programs: its zones once);
   the samples of those zones, their ADPCM packed. 0 when the song strikes no
   key, or out of memory */
static struct head *song_bank(void) {
  const struct preset *fp = PRESETS(full);
  const struct zone *fz = ZONES(full);
  const struct sample *fs = SAMPLES(full);
  u32 n = full->npresets;
  /* per preset of the bank: the keys struck with it, its first zone in the
     song's bank; per sample: its index there */
  u32(*pk)[4] = mx_heap_alloc(mx_heap_paged, n * 16 + 16, 16);
  u16 *pz = mx_heap_alloc(mx_heap_paged, n * 2 + 16, 16);
  u16 *smap = mx_heap_alloc(mx_heap_paged, full->nsamples * 2 + 16, 16);
  struct head *h = 0;
  if (!pk || !pz || !smap)
    goto out;
  memset(pk, 0, n * 16);
  memset(smap, 0xFF, full->nsamples * 2);
  u32 np = 0, nz = 0, ns = 0, adpcm = 0;
  for (int d = 0; d < 2; d++)
    for (int g = 0; g < 128; g++) {
      const u32 *k = keys[d][g];
      int i;
      if ((k[0] | k[1] | k[2] | k[3]) && (i = preset_of(full, d ? 128 : 0, g)) >= 0) {
        for (int w = 0; w < 4; w++)
          pk[i][w] |= k[w];
        np++;
      }
    }
  for (u32 i = 0; i < n; i++) {
    pz[i] = (u16)nz;
    if (pk[i][0] | pk[i][1] | pk[i][2] | pk[i][3])
      for (u32 j = 0; j < fp[i].nzones; j++) {
        const struct zone *z = &fz[fp[i].zone + j];
        if (!zone_struck(z, pk[i]) || z->sample >= full->nsamples)
          continue;
        nz++;
        if (smap[z->sample] == 0xFFFF)
          smap[z->sample] = (u16)ns++, adpcm += (fs[z->sample].size + 15) & ~15u;
      }
  }
  if (!np || !nz || !ns)
    goto out;
  u32 data = (u32)(sizeof *h + ns * sizeof(struct sample) + np * sizeof(struct preset) +
                   nz * sizeof(struct zone) + 63) & ~63u;
  h = mx_heap_alloc(mx_heap_paged, data + adpcm, 64);
  if (!h)
    goto out;
  h->magic = MAGIC, h->version = 1, h->nsamples = ns, h->npresets = np, h->nzones = nz;
  h->adpcm = adpcm, h->data = data, h->pad = 0;
  struct sample *hs = SAMPLES(h);
  u32 off = 0;
  for (u32 i = 0; i < full->nsamples; i++)
    if (smap[i] != 0xFFFF) {
      struct sample *t = &hs[smap[i]];
      *t = fs[i];
      t->offset = off;
      memcpy((u8 *)h + data + off, (const u8 *)full + full->data + fs[i].offset, fs[i].size);
      off += (fs[i].size + 15) & ~15u;
    }
  struct zone *hz = ZONES(h);
  for (u32 i = 0, zi = 0; i < n; i++)
    if (pk[i][0] | pk[i][1] | pk[i][2] | pk[i][3])
      for (u32 j = 0; j < fp[i].nzones; j++) {
        const struct zone *z = &fz[fp[i].zone + j];
        if (!zone_struck(z, pk[i]) || z->sample >= full->nsamples)
          continue;
        hz[zi] = *z;
        hz[zi].sample = smap[z->sample];
        zi++;
      }
  struct preset *hp = PRESETS(h);
  u32 pi = 0;
  for (int d = 0; d < 2; d++)
    for (int g = 0; g < 128; g++) {
      const u32 *k = keys[d][g];
      int i;
      if ((k[0] | k[1] | k[2] | k[3]) && (i = preset_of(full, d ? 128 : 0, g)) >= 0) {
        u32 nzi = (u32)i + 1 < n ? pz[i + 1] : nz;
        hp[pi].bank = (u16)(d ? 128 : 0), hp[pi].program = (u16)g;
        hp[pi].zone = pz[i], hp[pi].nzones = (u16)(nzi - pz[i]);
        pi++;
      }
    }
out:
  mx_heap_free(mx_heap_paged, pk);
  mx_heap_free(mx_heap_paged, pz);
  mx_heap_free(mx_heap_paged, smap);
  return h;
}

int mx_midi_load(const void *data, u32 size) {
  const struct head *h = data;
  mx_midi_free();
  if (size < sizeof *h || h->magic != MAGIC || h->version != 1 || h->data > size ||
      h->adpcm > size - h->data || (h->data & 15) ||
      h->data < sizeof *h + h->nsamples * sizeof(struct sample) + h->npresets * sizeof(struct preset) +
                    h->nzones * sizeof(struct zone))
    return -1;
  /* as mxsnd checks the tables it is given: each zone's sample, each preset's
     zones, each sample's ADPCM in the bank */
  const struct sample *fs = SAMPLES(h);
  const struct preset *fp = PRESETS(h);
  const struct zone *fz = ZONES(h);
  for (u32 i = 0; i < h->nsamples; i++)
    if (fs[i].rate > 192000 || fs[i].offset > h->adpcm || fs[i].size > h->adpcm - fs[i].offset)
      return -1;
  for (u32 i = 0; i < h->npresets; i++)
    if (fp[i].zone > h->nzones || fp[i].nzones > h->nzones - fp[i].zone)
      return -1;
  for (u32 i = 0; i < h->nzones; i++)
    if (fz[i].sample >= h->nsamples)
      return -1;
  full = h;
  mx__snd_music(1);
  return 0;
}

/* the song's bank out of SPU RAM and the IOP */
static void bank_drop(void) {
  if (!bank)
    return;
  mx__snd_music_data(MXSND_M_SONG, 0, 0, 0);
  mx__snd_music_data(MXSND_M_BANK, 0, 0, 0); /* its voices are silent when this is back */
  mx_snd_free(&whole);
  mx_heap_free(mx_heap_paged, bank);
  bank = 0;
}

void mx_midi_free(void) {
  if (!full)
    return;
  wanted = have_song = 0, song = 0;
  bank_drop();
  full = 0;
  mx__snd_music(0);
}

int mx_midi_song(const void *smf, u32 size) {
  wanted = have_song = 0, song = 0;
  if (!full || !size || song_keys(smf, size) < 0)
    return -1;
  struct head *h = song_bank();
  if (!h)
    return -1;
  /* the same bank as the song before's (the same song again): kept */
  if (bank && bank->data == h->data && bank->adpcm == h->adpcm && !memcmp(bank, h, h->data)) {
    mx_heap_free(mx_heap_paged, h);
    mx__snd_music_data(MXSND_M_SONG, 0, 0, 0);
  } else {
    bank_drop();
    if (mx_snd_load(&whole, (const u8 *)h + h->data, h->adpcm, 48000) < 0) {
      mx_heap_free(mx_heap_paged, h);
      return -2;
    }
    if (mx__snd_music_data(MXSND_M_BANK, h, h->data, whole.spu) < 0) {
      mx_snd_free(&whole);
      mx_heap_free(mx_heap_paged, h);
      return -1;
    }
    bank = h;
    mx_midi_volume(volume);
  }
  if (mx__snd_music_data(MXSND_M_SONG, smf, size, 0) < 0)
    return -1;
  song = smf, song_size = size, have_song = 1;
  return 0;
}

int mx_midi_play(int loop) {
  if (!have_song || mx__snd_music_cmd(MXSND_MO_PLAY, loop != 0, &at) < 0)
    return -1;
  wanted = 1, loops = loop, paused = 0;
  return 0;
}

void mx_midi_stop(void) {
  wanted = 0;
  if (bank)
    mx__snd_music_cmd(MXSND_MO_STOP, 0, &at);
}

void mx_midi_pause(int on) {
  paused = on != 0;
  if (bank)
    mx__snd_music_cmd(MXSND_MO_PAUSE, (u32)paused, &at);
}

void mx_midi_volume(int v) {
  volume = v < 0 ? 0 : v > 256 ? 256 : v;
  if (bank)
    mx__snd_music_cmd(MXSND_MO_VOLUME, (u32)volume, &at);
}

int mx_midi_playing(void) {
  int done, s;
  if (wanted && (s = mx__snd_music_status(at, &done)) >= 0 && done && !s)
    wanted = 0; /* it ended */
  return wanted;
}

/* snd.c: the sound is this program's again. The samples and, when another
   program had music, the tables and the song again (from its start) */
void mx__snd_front(void) {
  if (!bank)
    return;
  if (mx_snd_lost(&whole) && mx_snd_reload(&whole, (const u8 *)bank + bank->data) < 0)
    return;
  if (mx__snd_music_mine() || (!have_song && !wanted)) {
    mx__snd_music_cmd(MXSND_MO_FRONT, 0, &at);
    return;
  }
  have_song = have_song && wanted;
  if (mx__snd_music_data(MXSND_M_BANK, bank, bank->data, whole.spu) < 0) {
    wanted = have_song = 0;
    return;
  }
  mx_midi_volume(volume);
  if (have_song && mx__snd_music_data(MXSND_M_SONG, song, song_size, 0) == 0) {
    int p = paused;
    mx_midi_play(loops);
    if (p)
      mx_midi_pause(1);
  } else
    wanted = have_song = 0;
}
