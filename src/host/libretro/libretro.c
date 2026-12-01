/**************************************************************************************\
*                     LisaEm libretro core - host layer                                *
*                                                                                      *
*  Takes the place of src/host/wxui: it powers the emulated Lisa on, runs the 68000    *
*  one frame at a time, turns the Lisa's 1-bit video RAM into a frame, feeds the       *
*  COPS keyboard and mouse queues and renders the speaker beeps.                       *
*                                                                                      *
*  Released under the terms of the GNU Public License Version 2.0 like LisaEm.         *
\**************************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>

#include "libretro.h"

#include "vars.h"
#include "cpu68k.h"
#include "reg68k.h"
#include "keyscan.h"

#ifdef _WIN32
#define PATH_SEP '\\'
#define mkdir_p(p) mkdir(p)
#else
#define PATH_SEP '/'
#define mkdir_p(p) mkdir(p, 0755)
#endif

extern void disconnect_serial(int port);

#define FPS          60.0
#define SAMPLE_RATE  44100
#define LISA_HZ      5000000          /* the 68000 runs at 5 MHz */
#define MAX_W        720
#define MAX_H        431

static retro_environment_t        environ_cb;
static retro_video_refresh_t      video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t         input_poll_cb;
static retro_input_state_t        input_state_cb;
static retro_log_printf_t         log_cb;

static uint32_t framebuf[MAX_W * MAX_H];
static int16_t  audiobuf[(SAMPLE_RATE / 50 + 2) * 2];

static char system_dir[4096];
static char save_dir[4096];
static char floppy_path[4096];         /* the disk the next power-on inserts */
static int  have_floppy;

/* Disk control: the content, or the disks an .m3u lists, each as a working
 * copy in the save directory; RetroArch's Disc Control swaps them once the
 * Lisa has ejected the one in the drive (it has no eject button of its own). */
extern DC42ImageType Floppy_u;         /* floppy.c: the Lisa 2's drive */

#define MAX_DISKS 32
static char disk_paths[MAX_DISKS][4096];
static unsigned disk_count, disk_index;
static int  floppy_in;                 /* a disk is in the drive */

static int  lisa_on;                  /* powered and running */
static int  reboot_pending;           /* the 68000 code asked for a reboot */
static int  floppy_pending;           /* the content floppy is still to be inserted */
static int  frame_count;
static XTIMER frame_target;

/* options */
static int opt_ram_kb = 1024;
static int opt_profile = 1;
static int opt_mouse_speed = 100;     /* percent */

/* mouse, in Lisa screen coordinates */
static int mouse_x = 360, mouse_y = 182, mouse_btn;

/* keyboard events from the frontend's callback, sent to the COPS in retro_run */
#define KEYQ 256
static int keyq[KEYQ];
static int keyq_head, keyq_tail;

/* speaker */
static struct {
   int    active;
   uint8  pattern;                    /* the VIA shift register bits */
   double bit_samples;                /* output samples per bit */
   double pos;                        /* position inside the current bit */
   int    bit;
   int    level;                      /* amplitude */
   long   remaining;                  /* output samples left */
} tone;
static XTIMER last_sound_clk;
static uint16 last_t2;

static void log_msg(enum retro_log_level level, const char *fmt, ...)
{
   char buf[1024];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(buf, sizeof(buf), fmt, ap);
   va_end(ap);
   if (log_cb) log_cb(level, "[LisaEm] %s", buf);
   else        fprintf(stderr, "[LisaEm] %s", buf);
}

static void show_message(const char *msg)
{
   struct retro_message m;
   m.msg = msg; m.frames = 240;
   if (environ_cb) environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
   log_msg(RETRO_LOG_WARN, "%s\n", msg);
}

static void join_path(char *out, size_t n, const char *dir, const char *name)
{
   snprintf(out, n, "%s%c%s", dir, PATH_SEP, name);
}

static int file_exists(const char *p)
{
   FILE *f = fopen(p, "rb");
   if (!f) return 0;
   fclose(f);
   return 1;
}

static long file_size(const char *p)
{
   long s;
   FILE *f = fopen(p, "rb");
   if (!f) return -1;
   fseek(f, 0, SEEK_END); s = ftell(f); fclose(f);
   return s;
}

static int copy_file(const char *from, const char *to)
{
   char buf[65536];
   size_t n;
   FILE *in = fopen(from, "rb"), *out;
   if (!in) return -1;
   out = fopen(to, "wb");
   if (!out) { fclose(in); return -1; }
   while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
      if (fwrite(buf, 1, n, out) != n) { fclose(in); fclose(out); return -1; }
   fclose(in);
   return fclose(out) ? -1 : 0;
}

/* ===================================================================== */
/*  Functions the emulator calls on its host                             */
/* ===================================================================== */

uint8 evenparity(uint8 data)
{
   uint32 v = data;
   v ^= v >> 4; v &= 0xf;
   return !((0x6996 >> v) & 1);
}

uint8 oddparity(uint8 data)
{
   uint32 v = data;
   v ^= v >> 4; v &= 0xf;
   return (0x6996 >> v) & 1;
}

void messagebox(char *s, char *t)      { log_msg(RETRO_LOG_WARN, "%s: %s\n", t ? t : "", s ? s : ""); }
int  yesnomessagebox(char *s, char *t) { log_msg(RETRO_LOG_WARN, "%s: %s (yes)\n", t ? t : "", s ? s : ""); return 1; }

void contrastchange(void)              { }
void LisaScreenRefresh(void)           { }
void LisaRedrawPixels(void)            { }
void force_refresh(void)               { }
void eject_floppy_animation(void)      { floppy_in = 0; }
void floppy_motor_sounds(int track)    { (void)track; }
void on_lisa_exit(void)                { }
void rename_rompath(char *rompath)     { (void)rompath; }
void update_profile_preferences_path(char *f) { (void)f; }
void connect_serial_devices(void)      { }
void x_setstatusbar(char *text)        { (void)text; }
void pause_run(void)                   { }
void pause_for_screen(void)            { }
void resume_run(void)                  { }
void save_configs(void)                { }
void tracelog_screenshot(char *f)      { (void)f; }

/* serial ports: nothing is attached in the core */
void init_terminal_serial_port(int port)                    { (void)port; }
char read_serial_port_terminal(unsigned int port)           { (void)port; return 0; }
void write_serial_port_terminal(unsigned int port, char c)  { (void)port; (void)c; }
void lisa_console_output(uint8 c)                           { (void)c; }
void lpw_console_output(char *text)                         { (void)text; }
void lpw_console_output_c(char c)                           { (void)c; }
void ImageWriterLoop(int iw, uint8 c)                       { (void)iw; (void)c; }
int  ImageWriter_LisaEm_Init(int iwnum)                     { (void)iwnum; return 0; }
void iw_shutdown(void)                                      { }
void iw_enddocument(int i)                                  { (void)i; }
void iw_enddocuments(void)                                  { }
void iw_formfeed(int i)                                     { (void)i; }

void init_telnet_serial_port(int port)                      { (void)port; }
#if !defined(__MSVCRT__) && !defined(__SWITCH__)  /* z8530.c has these two for Windows */
int  poll_telnet_serial_read(int port)                      { (void)port; return 0; }
char read_serial_port_telnetd(unsigned int port)            { (void)port; return 0; }
void write_serial_port_telnetd(unsigned int port, char c)   { (void)port; (void)c; }
void init_pty_serial_port(int port)                         { (void)port; }
int  poll_pty_serial_read(int port)                         { (void)port; return 0; }
char read_serial_port_pty(int port)                         { (void)port; return 0; }
#endif
int  write_serial_port_pty(int port, uint8 data)            { (void)port; (void)data; return 0; }
void close_pty(int port)                                    { (void)port; }
void set_port_baud_tty(int port, uint32 baud)               { (void)port; (void)baud; }
void init_tty_serial_port(int port, char *config)           { (void)port; (void)config; }
int  poll_tty_serial_read(int port)                         { (void)port; return 0; }
char read_serial_port_tty(int port)                         { (void)port; return 0; }
int  write_serial_port_tty(int port, uint8 data)            { (void)port; (void)data; return 0; }
void close_tty(int port)                                    { (void)port; }

/* a new ProFile is always 10 MB, enough for the Office System and MacWorks */
int pickprofilesize(char *filename, int allowexisting)
{
   (void)filename; (void)allowexisting;
   return 1;
}

static void pram_path(char *out, size_t n) { join_path(out, n, save_dir, "lisaem.pram"); }

void save_pram(void)
{
   char p[4096];
   FILE *f;
   pram_path(p, sizeof(p));
   f = fopen(p, "wb");
   if (!f) return;
   fwrite(floppy_ram, 1, 1024, f);
   fclose(f);
}

static void load_pram(void)
{
   char p[4096];
   FILE *f;
   pram_path(p, sizeof(p));
   f = fopen(p, "rb");
   if (!f) return;
   if (fread(floppy_ram, 1, 1024, f) != 1024) log_msg(RETRO_LOG_WARN, "short PRAM file\n");
   fclose(f);
}

/* called from inside reg68k when the Lisa reboots: the machine is set up
   again after the CPU loop returns */
void lisa_rebooted(void)
{
   reboot_pending = 1;
}

void lisa_powered_off(void)
{
   lisa_on = 0;
   tone.active = 0;
   unvars();
   log_msg(RETRO_LOG_INFO, "the Lisa has powered off\n");
}

/* The speaker: the VIA's shift register pattern played as a square wave, as
 * LisaEmSoundWx.cpp builds it (11554 Hz, each bit for 1/8 of the T2 cycles). */
void sound_play(uint16 t2, uint8 SR, uint8 iorom)
{
   int cycles, eighth, iterations;
   (void)SR;
   if (t2 > 0xaf) return;
   if (last_t2 == t2 && cpu68k_clocks - last_sound_clk < 50000) return;
   last_t2 = t2; last_sound_clk = cpu68k_clocks;

   cycles = t2;
   if (!(iorom & 0x20)) cycles = cycles * 8 / 10;
   cycles = (cycles >> 1) + (cycles >> 2);
   eighth = cycles >> 3; if (eighth < 1) eighth = 1;
   if (cycles < 1) cycles = 1;

   iterations = (t2 > 0x90) ? 1 : (11554 * 2 * 10 * 8) / cycles;

   tone.pattern     = via[1].via[SHIFTREG];
   tone.bit_samples = (double)eighth * SAMPLE_RATE / 11554.0;
   tone.pos = 0; tone.bit = 0;
   tone.level       = (volume & 0x0f) << 11;
   tone.remaining   = (long)(tone.bit_samples * 8 * iterations);
   if (tone.remaining > SAMPLE_RATE * 3) tone.remaining = SAMPLE_RATE * 3;
   tone.active      = 1;
}

void sound_off(void)
{
   if (cpu68k_clocks - last_sound_clk < 50000) return;
   tone.active = 0;
}

static void render_audio(int frames)
{
   int i;
   for (i = 0; i < frames; i++)
   {
      int16_t s = 0;
      if (tone.active && tone.remaining > 0)
      {
         s = (tone.pattern & (1 << (tone.bit & 7))) ? tone.level : -tone.level;
         if (++tone.pos >= tone.bit_samples) { tone.pos -= tone.bit_samples; tone.bit++; }
         if (--tone.remaining <= 0) tone.active = 0;
      }
      audiobuf[i * 2] = audiobuf[i * 2 + 1] = s;
   }
   audio_batch_cb(audiobuf, frames);
}

/* ===================================================================== */
/*  Power on, as initialize_all_subsystems() in lisaem_wx.cpp            */
/* ===================================================================== */

static int find_rom(char *out, size_t n)
{
   static const char *merged[] = { "lisa" "/" "boot.rom", "lisa" "/" "lisa_boot.rom", "lisa_boot.rom", NULL };
   static const char *dirs[] = { "lisa", "", NULL };
   char hi[4096], lo[4096], p[4096];
   int i;

   for (i = 0; merged[i]; i++)
   {
      join_path(p, sizeof(p), system_dir, merged[i]);
      if (file_size(p) == 16384) { snprintf(out, n, "%s", p); return 0; }
   }

   /* the two halves MAME's lisa.zip carries: even bytes in 341-0175-h,
      odd bytes in 341-0176-h */
   for (i = 0; dirs[i]; i++)
   {
      char d[4096];
      if (dirs[i][0]) join_path(d, sizeof(d), system_dir, dirs[i]);
      else            snprintf(d, sizeof(d), "%s", system_dir);
      join_path(hi, sizeof(hi), d, "341-0175-h");
      join_path(lo, sizeof(lo), d, "341-0176-h");
      if (file_size(hi) == 8192 && file_size(lo) == 8192)
      {
         uint8 h[8192], l[8192], m[16384];
         FILE *f;
         int k;
         f = fopen(hi, "rb"); if (!f || fread(h, 1, 8192, f) != 8192) { if (f) fclose(f); return -1; } fclose(f);
         f = fopen(lo, "rb"); if (!f || fread(l, 1, 8192, f) != 8192) { if (f) fclose(f); return -1; } fclose(f);
         for (k = 0; k < 8192; k++) { m[k * 2] = h[k]; m[k * 2 + 1] = l[k]; }
         join_path(out, n, save_dir, "lisa_boot.rom");
         f = fopen(out, "wb");
         if (!f) return -1;
         fwrite(m, 1, 16384, f); fclose(f);
         return 0;
      }
   }
   return -1;
}

static int lisa_power_on(int with_floppy)
{
   char rom[4096], prof[4096];
   uint8 iorom = 0xa8;                 /* Lisa 2/5: 400K floppy, parallel ProFile */
   int i;

   buglog = stderr;
   load_pram();

   for (i = 0; i < 256; i++) eparity[i] = evenparity((uint8)i);
   segment1 = 0; segment2 = 0; start = 1;

   scc_a_port = NULL; scc_b_port = NULL;
   scc_a_IW = -1; scc_b_IW = -1;
   serial_a = 0; serial_b = 0;

   hle = 1;
   cheat_ram_test = 1;
   macworks4mb = 0;

   floppy_ram[0x18] = iorom;          /* ROMVER in floppy.c */
   floppy_iorom = iorom;
   init_floppy(iorom);

   bitdepth = 8;
   memset(serialnum, 0, 8);
   serialnumshiftcount = 0; serialnumshift = 0;

   init_cops();
   init_IRQ();
   init_vias();
   init_Profiles();

   switch (opt_ram_kb)
   {
      case 512:  maxlisaram = 0x100000; minlisaram = 0x080000; break;
      case 1536: maxlisaram = 0x200000; minlisaram = 0x080000; break;
      default:   maxlisaram = 0x180000; minlisaram = 0x080000; break;
   }
   TWOMEGMLIM = maxlisaram - 1;
   videolatchaddress = maxlisaram - 0x10000;
   videolatch = (maxlisaram >> 15) - 1;
   lastvideolatch = videolatch; lastvideolatchaddress = videolatchaddress;

   if (lisaram) free(lisaram);
   lisaram = (uint8 *)malloc(2 * 1024 * 1024 + 1024);
   if (!lisaram) { show_message("LisaEm: out of memory"); return -1; }
   memset(lisaram, 0xff, 2 * 1024 * 1024 + 511);

   set_keyboard_id(-1);

   {  /* the default serial number LisaConfig.h uses */
      static const char *sn = "ff000000000000ff0000000000000000";
      for (i = 0; i < 16; i++)
      {
         char b[3] = { sn[i * 2], sn[i * 2 + 1], 0 };
         serialnum240[i] = (uint8)strtol(b, NULL, 16);
      }
      vidfixromchk(serialnum240);
   }

   disconnect_serial(0);
   disconnect_serial(1);
   initialize_scc(0);

   softmemerror = 0; harderror = 0; videoirq = 0; bustimeout = 0; videobit = 0;

   reg68k_sanity_check_bitorder();
   cpu68k_init();
   init_lisa_mmu();
   init_ipct_allocator();

   if (find_rom(rom, sizeof(rom)) || read_rom(rom, lisarom))
   {
      show_message("LisaEm: Lisa boot ROM missing: system/lisa/341-0175-h + 341-0176-h (MAME lisa set) or system/lisa/boot.rom");
      return -1;
   }
   if (checkromchksum()) log_msg(RETRO_LOG_WARN, "boot ROM checksum does not match\n");
   fixromchk();
   romless = 0;

   if (has_xl_screenmod())
   {
      lisa_vid_size_x = 608; lisa_vid_size_y = 431; lisa_vid_size_xbytes = 76;
      has_lisa_xl_screenmod = 1;
   }
   else
   {
      lisa_vid_size_x = 720; lisa_vid_size_y = 364; lisa_vid_size_xbytes = 90;
      has_lisa_xl_screenmod = 0;
   }

   /* the ProFile on the built-in parallel port */
   if (opt_profile)
   {
      join_path(prof, sizeof(prof), save_dir, "lisaem-profile.dc42");
      if (!via[2].ProFile) via[2].ProFile = (ProFileType *)calloc(1, sizeof(ProFileType));
      if (profile_mount(prof, via[2].ProFile))
      {
         free(via[2].ProFile); via[2].ProFile = NULL;
         log_msg(RETRO_LOG_WARN, "could not attach the ProFile %s\n", prof);
      }
      else
      {
         via[2].ProFile->vianum = 2;
         ProfileReset(via[2].ProFile);
      }
   }

   memset(dualparallelrom, 0xff, 2048);
   disable_vidram(); videoramdirty = 32768;
   cpu68k_reset();

   contrast = 0;
   presspowerswitch();

   /* the floppy goes in while the boot ROM runs, see retro_run; a reboot
      of the Lisa's own ejects it, as LisaEm does */
   floppy_pending = with_floppy && have_floppy;
   floppy_in = 0;
   lisa_on = 1;
   frame_target = cpu68k_clocks;
   return 0;
}

static void lisa_shutdown(void);

/* the Lisa restarted itself: power on again, the floppy ejected */
static void lisa_reboot(void)
{
   save_pram();
   profile_unmount();
   unvars();
   dc42_close_image(&Floppy_u);
   lisa_power_on(0);
}

static void lisa_shutdown(void)
{
   if (lisa_on) { save_pram(); profile_unmount(); }
   dc42_close_image(&Floppy_u);
   floppy_in = 0;
   lisa_on = 0;
   unvars();
}

/* ===================================================================== */
/*  Input                                                                */
/* ===================================================================== */

static int lisa_key(unsigned k)
{
   switch (k)
   {
      case RETROK_BACKQUOTE:    return KEYCODE_TILDE;
      case RETROK_1: return KEYCODE_1; case RETROK_2: return KEYCODE_2; case RETROK_3: return KEYCODE_3;
      case RETROK_4: return KEYCODE_4; case RETROK_5: return KEYCODE_5; case RETROK_6: return KEYCODE_6;
      case RETROK_7: return KEYCODE_7; case RETROK_8: return KEYCODE_8; case RETROK_9: return KEYCODE_9;
      case RETROK_0: return KEYCODE_0;
      case RETROK_MINUS:        return KEYCODE_MINUS;
      case RETROK_EQUALS:       return KEYCODE_PLUS;
      case RETROK_BACKSPACE:    return KEYCODE_BACKSPACE;
      case RETROK_TAB:          return KEYCODE_TAB;
      case RETROK_q: return KEYCODE_Q; case RETROK_w: return KEYCODE_W; case RETROK_e: return KEYCODE_E;
      case RETROK_r: return KEYCODE_R; case RETROK_t: return KEYCODE_T; case RETROK_y: return KEYCODE_Y;
      case RETROK_u: return KEYCODE_U; case RETROK_i: return KEYCODE_I; case RETROK_o: return KEYCODE_O;
      case RETROK_p: return KEYCODE_P;
      case RETROK_LEFTBRACKET:  return KEYCODE_OBRAK;
      case RETROK_RIGHTBRACKET: return KEYCODE_CBRAK;
      case RETROK_BACKSLASH:    return KEYCODE_BSLASH;
      case RETROK_CAPSLOCK:     return KEYCODE_CAPSLOCK;
      case RETROK_a: return KEYCODE_A; case RETROK_s: return KEYCODE_S; case RETROK_d: return KEYCODE_D;
      case RETROK_f: return KEYCODE_F; case RETROK_g: return KEYCODE_G; case RETROK_h: return KEYCODE_H;
      case RETROK_j: return KEYCODE_J; case RETROK_k: return KEYCODE_K; case RETROK_l: return KEYCODE_L;
      case RETROK_SEMICOLON:    return KEYCODE_COLON;
      case RETROK_QUOTE:        return KEYCODE_QUOTE;
      case RETROK_RETURN:       return KEYCODE_RETURN;
      case RETROK_LSHIFT: case RETROK_RSHIFT: return KEYCODE_SHIFT;
      case RETROK_z: return KEYCODE_Z; case RETROK_x: return KEYCODE_X; case RETROK_c: return KEYCODE_C;
      case RETROK_v: return KEYCODE_V; case RETROK_b: return KEYCODE_B; case RETROK_n: return KEYCODE_N;
      case RETROK_m: return KEYCODE_M;
      case RETROK_COMMA:        return KEYCODE_COMMA;
      case RETROK_PERIOD:       return KEYCODE_DOT;
      case RETROK_SLASH:        return KEYCODE_FSLASHQ;
      case RETROK_LALT:         return KEYCODE_LOPTION;
      case RETROK_RALT:         return KEYCODE_ROPTION;
      case RETROK_LCTRL: case RETROK_RCTRL:
      case RETROK_LSUPER: case RETROK_RSUPER:
      case RETROK_LMETA: case RETROK_RMETA:  return KEYCODE_COMMAND;
      case RETROK_SPACE:        return KEYCODE_SPACE;
      case RETROK_KP_ENTER:     return KEYCODE_ENTERNUM;
      case RETROK_NUMLOCK:      return KEYCODE_CLEAR;
      case RETROK_KP_MINUS:     return KEYCODE_MINUS_NUM;
      case RETROK_KP_PLUS:      return KEYCODE_PLUS_NUM;
      case RETROK_KP_MULTIPLY:  return KEYCODE_STAR_NUM;
      case RETROK_KP_DIVIDE:    return KEYCODE_FSLASH;
      case RETROK_KP7: return KEYCODE_7NUM; case RETROK_KP8: return KEYCODE_8NUM; case RETROK_KP9: return KEYCODE_9NUM;
      case RETROK_KP4: return KEYCODE_4NUM; case RETROK_KP5: return KEYCODE_5NUM; case RETROK_KP6: return KEYCODE_6NUM;
      case RETROK_KP1: return KEYCODE_1NUM; case RETROK_KP2: return KEYCODE_2NUM; case RETROK_KP3: return KEYCODE_3NUM;
      case RETROK_KP0: return KEYCODE_0NUM;
      case RETROK_KP_PERIOD:    return KEYCODE_DOTNUM;
      case RETROK_LEFT:         return KEYCODE_CURSORL;
      case RETROK_RIGHT:        return KEYCODE_CURSORR;
      case RETROK_UP:           return KEYCODE_CURSORU;
      case RETROK_DOWN:         return KEYCODE_CURSORD;
      default: return -1;
   }
}

static void RETRO_CALLCONV keyboard_cb(bool down, unsigned keycode, uint32_t character, uint16_t mod)
{
   int k = lisa_key(keycode);
   (void)character; (void)mod;
   if (k < 0) return;
   if (((keyq_tail + 1) % KEYQ) == keyq_head) return;
   keyq[keyq_tail] = k | (down ? KEY_DOWN : KEY_UP);
   keyq_tail = (keyq_tail + 1) % KEYQ;
}

static void handle_input(void)
{
   int dx, dy, btn, moved = 0;

   while (keyq_head != keyq_tail)
   {
      send_cops_keycode(keyq[keyq_head]);
      keyq_head = (keyq_head + 1) % KEYQ;
   }

   dx = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
   dy = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
   btn = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) ? 1 : 0;

   /* the RetroPad moves the mouse too: d-pad / left stick, A or B clicks */
   {
      int ax = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
      int ay = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT))  dx -= 4;
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT)) dx += 4;
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP))    dy -= 4;
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN))  dy += 4;
      if (ax > 4096 || ax < -4096) dx += ax / 4096;
      if (ay > 4096 || ay < -4096) dy += ay / 4096;
      if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A) ||
          input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B)) btn = 1;
   }

   if (dx || dy)
   {
      mouse_x += dx * opt_mouse_speed / 100;
      mouse_y += dy * opt_mouse_speed / 100;
      if (mouse_x < 0) mouse_x = 0;
      if (mouse_y < 0) mouse_y = 0;
      if (mouse_x > lisa_vid_size_x - 1) mouse_x = lisa_vid_size_x - 1;
      if (mouse_y > lisa_vid_size_y - 1) mouse_y = lisa_vid_size_y - 1;
      moved = 1;
   }
   if (btn != mouse_btn)
   {
      add_mouse_event(mouse_x, mouse_y, btn ? 1 : -1);
      mouse_btn = btn;
   }
   else if (moved)
      add_mouse_event(mouse_x, mouse_y, 0);
}

/* ===================================================================== */
/*  Video                                                                */
/* ===================================================================== */

static void render_video(void)
{
   int w = lisa_vid_size_x, h = lisa_vid_size_y, xb = lisa_vid_size_xbytes;
   int x, y, c = contrast;
   uint32_t white, black;

   if (w <= 0 || w > MAX_W) w = 720;
   if (h <= 0 || h > MAX_H) h = 364;
   if (xb <= 0) xb = 90;

   if (!lisa_on || !lisaram || c >= 0xe0)
   {
      memset(framebuf, 0, sizeof(uint32_t) * w * h);
   }
   else
   {
      int mc;
      if (c <= 0x40) c = 0x42;
      mc = 0x88 + (0x7f ^ (c >> 1));
      if (mc > 240) mc = 240;
      white = ((uint32_t)mc << 16) | ((uint32_t)mc << 8) | (uint32_t)(mc + 25 > 255 ? 255 : mc + 25);
      black = 25;
      for (y = 0; y < h; y++)
      {
         uint32_t *out = framebuf + y * w;
         for (x = 0; x < w; x += 8)
         {
            uint32 a = (y * xb + (x >> 3)) & 32767;
            uint8  v = lisaram[videolatchaddress + a];
            int b;
            for (b = 0; b < 8; b++) out[x + b] = (v & (0x80 >> b)) ? black : white;
         }
      }
   }
   video_cb(framebuf, w, h, w * sizeof(uint32_t));
}

/* ===================================================================== */
/*  libretro API                                                         */
/* ===================================================================== */

static void update_variables(void)
{
   struct retro_variable var;

   var.key = "lisaem_ram"; var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      opt_ram_kb = atoi(var.value);

   var.key = "lisaem_profile"; var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      opt_profile = !strcmp(var.value, "enabled");

   var.key = "lisaem_mouse_speed"; var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      opt_mouse_speed = atoi(var.value);
}

void retro_set_environment(retro_environment_t cb)
{
   static const struct retro_variable vars[] = {
      { "lisaem_ram",         "Memory (restart); 1024|512|1536" },
      { "lisaem_profile",     "ProFile Hard Disk (restart); enabled|disabled" },
      { "lisaem_mouse_speed", "Mouse Speed (%); 100|50|75|125|150|200|300" },
      { NULL, NULL }
   };
   static const struct retro_controller_description port[] = {
      { "Mouse and Keyboard", RETRO_DEVICE_MOUSE },
   };
   static const struct retro_controller_info ports[] = {
      { port, 1 }, { NULL, 0 }
   };
   bool no_game = true;
   struct retro_log_callback logging;

   environ_cb = cb;
   if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) log_cb = logging.log;
   cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void *)vars);
   cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);
   cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_game);
}

void retro_set_video_refresh(retro_video_refresh_t cb)           { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb)             { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb)                 { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb)               { input_state_cb = cb; }
void retro_set_controller_port_device(unsigned port, unsigned device) { (void)port; (void)device; }

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name     = "LisaEm";
   info->library_version  = "1.2.7";
   info->valid_extensions = "dc42|image|dc|img|dsk|m3u";
   info->need_fullpath    = true;
   info->block_extract    = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   int w = lisa_vid_size_x > 0 ? lisa_vid_size_x : 720;
   int h = lisa_vid_size_y > 0 ? lisa_vid_size_y : 364;
   info->geometry.base_width   = w;
   info->geometry.base_height  = h;
   info->geometry.max_width    = MAX_W;
   info->geometry.max_height   = MAX_H;
   /* LisaEm shows the 720x364 screen as 720x500: the Lisa's pixels are tall */
   info->geometry.aspect_ratio = (h == 364) ? 720.0f / 500.0f : 4.0f / 3.0f;
   info->timing.fps            = FPS;
   info->timing.sample_rate    = SAMPLE_RATE;
}

void retro_init(void)
{
   const char *dir = NULL;
   struct retro_keyboard_callback kb = { keyboard_cb };
   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
   unsigned level = 5;

   if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir) snprintf(system_dir, sizeof(system_dir), "%s", dir);
   else snprintf(system_dir, sizeof(system_dir), ".");
   dir = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir) snprintf(save_dir, sizeof(save_dir), "%s%clisaem", dir, PATH_SEP);
   else snprintf(save_dir, sizeof(save_dir), "%s%clisaem", system_dir, PATH_SEP);
   mkdir_p(save_dir);

   environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
   environ_cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &kb);
   environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);

   lisa_vid_size_x = 720; lisa_vid_size_y = 364; lisa_vid_size_xbytes = 90;
}

void retro_deinit(void)
{
   lisa_shutdown();
   if (lisaram) { free(lisaram); lisaram = NULL; }
}

/* the Lisa writes to its floppies: each disk is used as a working copy in the
   save directory, so the original stays as it is (and read-only content still
   boots) */
static void add_disk(const char *path)
{
   const char *base = strrchr(path, '/');
   const char *b2 = strrchr(path, '\\');
   char *out;
   if (disk_count >= MAX_DISKS) return;
   if (b2 > base) base = b2;
   base = base ? base + 1 : path;
   out = disk_paths[disk_count];
   join_path(out, 4096, save_dir, base);
   if (!file_exists(out) && copy_file(path, out)) snprintf(out, 4096, "%s", path);
   disk_count++;
}

static void read_m3u(const char *m3u)
{
   char dir[4096], line[4096], full[8192];
   const char *sl = strrchr(m3u, '/'), *s2 = strrchr(m3u, '\\');
   FILE *f = fopen(m3u, "r");
   if (s2 > sl) sl = s2;
   snprintf(dir, sizeof(dir), "%.*s", sl ? (int)(sl - m3u) : 0, m3u);
   if (!f) return;
   while (fgets(line, sizeof(line), f))
   {
      char *e = line + strlen(line);
      while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
      if (!line[0] || line[0] == '#') continue;
      if (line[0] == '/' || line[0] == '\\' || (line[1] == ':' && line[0])) snprintf(full, sizeof(full), "%s", line);
      else if (dir[0]) snprintf(full, sizeof(full), "%s%c%s", dir, PATH_SEP, line);
      else snprintf(full, sizeof(full), "%s", line);
      add_disk(full);
   }
   fclose(f);
}

static bool RETRO_CALLCONV set_eject_state(bool ejected)
{
   if (ejected) return !floppy_in;          /* only the Lisa ejects a disk */
   if (floppy_in) return true;
   if (disk_index >= disk_count || !lisa_on) return false;
   if (floppy_insert(disk_paths[disk_index])) return false;
   floppy_in = 1;
   return true;
}
static bool RETRO_CALLCONV get_eject_state(void)              { return !floppy_in; }
static unsigned RETRO_CALLCONV get_image_index(void)          { return disk_index; }
static unsigned RETRO_CALLCONV get_num_images(void)           { return disk_count; }
static bool RETRO_CALLCONV set_image_index(unsigned i)
{
   if (floppy_in) return false;
   if (i > disk_count) return false;
   disk_index = i;
   return true;
}
static bool RETRO_CALLCONV replace_image_index(unsigned i, const struct retro_game_info *info)
{
   if (i >= disk_count) return false;
   if (!info || !info->path)
   {
      memmove(disk_paths[i], disk_paths[i + 1], (disk_count - i - 1) * sizeof(disk_paths[0]));
      disk_count--;
      if (disk_index > i || disk_index >= disk_count) disk_index = disk_index ? disk_index - 1 : 0;
      return true;
   }
   {
      unsigned keep = disk_count;
      disk_count = i;
      add_disk(info->path);
      disk_count = keep;
   }
   return true;
}
static bool RETRO_CALLCONV add_image_index(void)
{
   if (disk_count >= MAX_DISKS) return false;
   disk_paths[disk_count++][0] = 0;
   return true;
}
static bool RETRO_CALLCONV set_initial_image(unsigned i, const char *path)
{
   (void)path;
   if (i < disk_count) disk_index = i;
   return true;
}
static bool RETRO_CALLCONV get_image_path(unsigned i, char *path, size_t len)
{
   if (i >= disk_count || !disk_paths[i][0]) return false;
   snprintf(path, len, "%s", disk_paths[i]);
   return true;
}
static bool RETRO_CALLCONV get_image_label(unsigned i, char *label, size_t len)
{
   const char *b, *b2;
   if (i >= disk_count || !disk_paths[i][0]) return false;
   b = strrchr(disk_paths[i], '/'); b2 = strrchr(disk_paths[i], '\\');
   if (b2 > b) b = b2;
   snprintf(label, len, "%s", b ? b + 1 : disk_paths[i]);
   return true;
}

static void set_disk_control(void)
{
   static struct retro_disk_control_ext_callback ext = {
      set_eject_state, get_eject_state, get_image_index, set_image_index, get_num_images,
      replace_image_index, add_image_index, set_initial_image, get_image_path, get_image_label
   };
   static struct retro_disk_control_callback cb = {
      set_eject_state, get_eject_state, get_image_index, set_image_index, get_num_images,
      replace_image_index, add_image_index
   };
   unsigned v = 0;
   if (environ_cb(RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION, &v) && v >= 1)
      environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE, &ext);
   else
      environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &cb);
}

bool retro_load_game(const struct retro_game_info *game)
{
   update_variables();
   have_floppy = 0;

   disk_count = 0;
   disk_index = 0;
   if (game && game->path && game->path[0])
   {
      size_t l = strlen(game->path);
      const char *x = game->path + (l > 4 ? l - 4 : l);
      if (l > 4 && x[0] == '.' && (x[1] | 0x20) == 'm' && x[2] == '3' && (x[3] | 0x20) == 'u') read_m3u(game->path);
      else add_disk(game->path);
      if (!disk_count)
      {
         show_message("LisaEm: the .m3u lists no disk");
         return false;
      }
      snprintf(floppy_path, sizeof(floppy_path), "%s", disk_paths[0]);
      have_floppy = 1;
   }
   set_disk_control();

   if (lisa_power_on(1)) return false;
   return true;
}

void retro_unload_game(void) { lisa_shutdown(); }

void retro_reset(void)
{
   lisa_shutdown();
   if (disk_count) snprintf(floppy_path, sizeof(floppy_path), "%s", disk_paths[disk_index]);
   lisa_power_on(1);
}

void retro_run(void)
{
   bool updated = false;
   int guard = 0;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) update_variables();

   input_poll_cb();
   if (lisa_on) handle_input();

   if (lisa_on)
   {
      frame_target += LISA_HZ / 60;
      if (frame_target < cpu68k_clocks) frame_target = cpu68k_clocks + LISA_HZ / 60;

      while (lisa_on && cpu68k_clocks < frame_target && guard++ < 10000)
      {
         XTIMER left = frame_target - cpu68k_clocks;
         reg68k_external_execute((int32)(left > 50000 ? 50000 : left));

         if (pc24 & 1)                         /* the Lisa rebooted */
         {
            if (lisa_ram_safe_getlong(context, 12) & 1)
            {
               lisa_reboot();
               break;
            }
         }
         if (reboot_pending)
         {
            reboot_pending = 0;
            lisa_reboot();
            break;
         }
         if (!lisa_on) break;
         get_next_timer_event();
         seek_mouse_event();
      }

      if (++frame_count % 6 == 0 && lisa_on) decisecond_clk_tick();   /* COPS 1/10 s clock */

      /* As LisaEm does with a floppy from its command line: insert it while
         the boot ROM runs (3 to 6 s after power on) and press Apple-2, the
         ROM's "start up from the floppy" key. */
      if (floppy_pending && lisa_on && running_lisa_os == LISA_ROM_RUNNING &&
          cpu68k_clocks > 15000000 && cpu68k_clocks < 30000000)
      {
         int r = floppy_insert(floppy_path);
         floppy_pending = 0;
         if (r) log_msg(RETRO_LOG_WARN, "floppy_insert(%s) returned %d\n", floppy_path, r);
         else { floppy_in = 1; apple_2(); }
      }
   }

   render_video();
   render_audio(SAMPLE_RATE / 60);
}

size_t retro_serialize_size(void)                       { return 0; }
bool   retro_serialize(void *data, size_t size)         { (void)data; (void)size; return false; }
bool   retro_unserialize(const void *data, size_t size) { (void)data; (void)size; return false; }
void   retro_cheat_reset(void)                          { }
void   retro_cheat_set(unsigned i, bool e, const char *c) { (void)i; (void)e; (void)c; }
bool   retro_load_game_special(unsigned t, const struct retro_game_info *g, size_t n) { (void)t; (void)g; (void)n; return false; }
unsigned retro_get_region(void)                         { return RETRO_REGION_NTSC; }
void  *retro_get_memory_data(unsigned id)               { (void)id; return NULL; }
size_t retro_get_memory_size(unsigned id)               { (void)id; return 0; }
