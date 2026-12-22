/*-------------------------------------------------------------------------------
 * dsd_web.c
 * DSD-FME web interface glue (runs on the decoder thread)
 *
 * web_poll is called once per getFrameSync pass. It drains the command queue
 * filled by the server thread, applies changes to opts/state (safe, since only
 * this thread touches the decoder), builds and broadcasts a status snapshot,
 * and runs the scanner, auto-tune and auto-decode state machines.
 *-----------------------------------------------------------------------------*/

#include "dsd_web.h"
#include "git_ver.h"
#include "synctype.h"
#include "bp.h"      //BPK[256] Basic Privacy lookup table
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <locale.h>

#ifdef USE_RTLSDR
#include <rtl-sdr.h>
#endif

//decoder keys the web UI knows, "autodecode" (bookmarks) hands the channel to the auto-decode machine
static const char * web_modes[] = { "auto", "tdma", "p25p1", "p25p2", "dmr", "nxdn48", "nxdn96", "dpmr",
  "ysf", "dstar", "m17", "provoice", "edacs", "analog", "wfm", "autodecode", NULL };

//band scan
#define BS_MAX_RANGES 16
#define BS_MAX_PEAKS  48
#define BS_MAX_SKIP   256
#define BS_MAX_EXCL   64
#define BS_EXCL_TOL   3000   //Hz around an excluded frequency (carrier centers are measured, not exact)
#define BS_SETTLE     0.35   //seconds after a retune before the spectrum shows the new window (USB transfers are ~130 ms)
#define BS_SKIP_SECS  1800.0 //how long a carrier no decoder locked on is left alone
enum { BS_OFF = 0, BS_TUNE, BS_PROBE, BS_FOUND, BS_FIXED };

//bookmark scan
#define SC_DWELL    0.25 //seconds a quiet bookmark is listened to once its retune settled
#define SC_SYNC     1.5  //least time an open channel gives a decoder that plays no analog to find its sync
#define SC_MAX_SKIP 64
enum { SC_OFF = 0, SC_HOP, SC_LISTEN };

//auto-tune and Previous / Next (both take carriers the way the band scan finds them)
#define PK_THR_DB   8.0f  //dB a carrier stands over the noise floor (the band scan's default is 10)
#define PK_GAP      3000  //Hz: a carrier closer than this to the tuned frequency is the one tuned to
#define AT_REACH    7000  //Hz: auto-tune centres a carrier this close to the tuned frequency...
#define AT_FOLLOW   2500  //...and once centred follows only its drift, so it never moves to another channel
#define AT_DEADBAND 1000  //Hz off centre left alone (a carrier's measured center moves by a few hundred Hz)
#define AT_MEASURE  1.0   //seconds of settled spectra summed for each look...
#define AT_HOLD     5.0   //...once it has the carrier centred (what a carrier sends moves the center of 1 s by a kHz)...
#define PK_MEASURE  0.3   //...and for a step (one frame is too lumpy for a 4FSK carrier's extent and center)
#define PK_WAIT     4.0   //seconds a step waits for spectra of the tuned frequency
#define SK_OVERLAP  12500 //Hz the views of a seek overlap by, so a carrier on the edge of one is in the next
#define RTL_FMIN    24000000LL    //RTL-SDR tuning range, for the band scan and the seek
#define RTL_FMAX    1800000000LL

typedef struct
{
  long long freq; //Hz, power weighted center
  float snr;      //dB over the noise floor
  int width;      //Hz at -6 dB
} bs_peak;

//spectra of the tuned frequency, summed (auto-tune, Previous / Next); a retune (do_tune) empties it
typedef struct
{
  int frames, bins;
  uint32_t rate;
  long long center;
  double t0, t1;         //when the first spectrum summed began, and the newest one ended
  uint64_t seq;
  float sum[16384];
} spec_sum;

//an unbroken sync being watched: when it began, the window it is judged on (see hold_ok)
typedef struct
{
  double since;          //0 = no sync
  double win_t;          //start of the current window and the frame counters there
  unsigned long win_frames;
  unsigned long win_good;
  int trusted;           //the last closed window passed
  int ever;              //some window of this hold passed
} sync_hold;

static struct
{
  dsd_opts * opts;
  dsd_state * state;
  int inited;

  double last_status;
  double status_interval;

  double last_tune;      //the last retune through do_tune (spectrum_now): spectra from before it are stale

  //auto tune: keep the carrier on the tuned channel centred
  int auto_tune;
  int at_lock;           //it has a carrier centred: only that one's drift is followed, until the next retune
  spec_sum at_sum;

  //Previous / Next: step to the neighbouring carrier in the spectrum
  int pk_steps;          //steps asked for and not made yet, + up, - down
  int pk_client;         //browser that asked, for the line under the buttons
  double pk_t;           //when the step or seek view waited for was asked for (or the one before it made)
  spec_sum pk_sum;

  //« »: seek, as Previous / Next, hopping a view on when none is in this one
  int sk_dir;            //running: +1 up, -1 down, 0 none
  int sk_hops;           //views it hopped to
  int sk_until;          //Until found: it hops on until a carrier turns up, else one hop a press
  long long sk_limit;    //how far the views searched reach: their top going up, their bottom going down
  int sk_client;

  //auto decode (the sync detector hears what the channel carries, the decoder is switched to it)
  int auto_decode;
  int ad_analog;         //verdict: analog FM (AUTO and the sync detector keep listening)
  int ad_locked;         //sync has held long enough to trust it
  double ad_quiet;       //the detector's listening time when a sync was last heard or held
  int ad_try;            //protocol (web_detect_get) the decoder was switched to, its sync not held yet; -1 none
  double ad_try_listen;  //the detector's listening time then
  double ad_try_t;
  unsigned ad_reject;    //protocols whose sync didn't hold on this channel, or heard inverted (a bit each)
  sync_hold ad_hold;     //the current unbroken sync
  unsigned long frames;  //frames the decoder accepted (web_frame_tap)
  unsigned long good;    //frames whose FEC checked out (web_frame_good)

  //analog (non digital) audio passthrough
  int auto_analog;       //analog fallback in AUTO and auto-decode
  int user_monitor;      //Monitor toggle (or -8)
  int wfm;               //the decoder is set to broadcast FM (dsd_web_wfm.c demodulates, the decoder idles)
  int gain_manual;       //last manual RTL LNA gain (dB), where the slider sits while hardware AGC runs
  int udpa_tried;        //UDP analog socket is opened on demand, once
  double analog_last;    //last time analog audio went out
  int cosine_default;    //RRC filter setting to restore after M17

  //band scan: sweep the RTL, try every carrier with the digital decoders, bookmark what locks
  int bs_state;
  long long bs_lo[BS_MAX_RANGES], bs_hi[BS_MAX_RANGES];
  int bs_nranges;
  int bs_range, bs_win_k, bs_win_n;   //range being swept, window in it, windows in it
  int bs_win_idx, bs_win_total, bs_pass;
  long long bs_span;                  //usable width of one window
  long long bs_rate;                  //capture rate
  long long bs_win, bs_plo, bs_phi;   //window center and edges
  long long bs_tuned;                 //where the dongle sits for that window (between channels)
  float bs_noise;                     //channel level between carriers, sets the probe squelch
  float bs_thr_db;
  int bs_skip_known, bs_keep_going;
  double bs_t;                        //last retune, or the lock while in BS_FOUND
  uint64_t bs_seq;
  int bs_frames, bs_nbins;
  float bs_acc[16384];                //summed spectra of the window
  bs_peak bs_peaks[BS_MAX_PEAKS];     //carriers queued in the window
  int bs_npeaks, bs_peak_idx;
  int bs_find;                        //protocol the sync detector heard on the carrier, -1 none yet
  double bs_find_listen, bs_find_t;  //its listening time then, and when
  unsigned bs_reject;                 //protocols whose sync didn't hold on the carrier (a bit each)
  double bs_quiet, bs_quiet_t;        //listening time and clock when the listening for a (next) find began
  double bs_gone_since;
  sync_hold bs_hold;
  int bs_lock_sync;                   //sync type that locked
  int bs_analog;                      //the find is analog FM (a CTCSS tone or DCS code)
  float bs_near[8];                   //strongest neighbor in the last spectra while probing, dB over the carrier
  int bs_near_n;
  char bs_tone[16];                   //the tone of an analog find
  struct { long long freq; char tone[16]; } bs_an[32]; //analog finds of this scan, for telling leaks apart
  int bs_nan;
  uint64_t bs_near_seq;
  char bs_desc[96];                   //name for the bookmark, refined while it decodes
  int bs_found;
  long long bs_last_freq;
  char bs_last_name[96];
  long long bs_skip_f[BS_MAX_SKIP];   //live carriers no decoder locked on
  double bs_skip_t[BS_MAX_SKIP];
  int bs_nskip;
  long long bs_ex_lo[BS_MAX_EXCL];   //user exclusions, tolerance included
  long long bs_ex_hi[BS_MAX_EXCL];
  int bs_nex;
  int bs_saved_fps, bs_saved_avg, bs_saved_sql;
  char bs_saved_mode[16];
  char bs_msg[128];

  //bookmark scan: step through the selected bookmarks, each with its own decoder, and stop on the active ones
  int sc_state;
  int sc_held;                        //Hold: stay on this bookmark
  web_bookmark sc_bm;                 //the one tuned (a copy: the list can change meanwhile)
  double sc_ready;                    //its retune has settled from then on
  double sc_view_t;                   //and the spectrum shows it from then on
  double sc_check;                    //listening for activity on it since then (SC_HOP)
  double sc_open, sc_last;            //found active then, and last heard active (SC_LISTEN)
  int sc_synced;                      //its decoder synced since it was found active
  float sc_hang;                      //s it is listened to after it goes quiet
  int sc_skip[SC_MAX_SKIP];           //passed over until found quiet (Skip, a signal its decoder doesn't take)
  int sc_nskip;
  int sc_inview;                      //selected bookmarks the spectrum showed quiet at the last step
  int sc_rest;                        //nothing else to tune then: the receiver stayed where it is
  char sc_mode0[16], sc_mod0[8];      //decoder and modulation from before the scan, for bookmarks that keep it
  char sc_msg[128];

  //squelch: Auto floor holds it a margin over the noise floor of the spectrum
  int sq_auto;
  int sq_margin;                      //dB over the floor, for Auto floor and Channel floor
  int sq_mine;                        //level last set here, another one was set elsewhere
  int sq_scan;                        //the band scan had the squelch
  double sq_t;                        //last run
  double sq_reset_t;                  //last retune or RF setting change
  long sq_freq;                       //frequency sq_chan belongs to
  float sq_floor;                     //noise floor in RMS units, 0 until measured
  float sq_floor_db;                  //the same per bin, in dB as the spectrum shows it
  float sq_chan;                      //quiet level of the tuned frequency (RMS), 0 until measured
  spectrum_frame sq_sf;
  uint64_t sq_seq;
  int sq_frames, sq_ffts, sq_bins;    //spectra summed in sq_acc, the FFTs in them, their size
  int sq_new;                         //no floor taken since the last retune or RF change
  double sq_floor_t;                  //when the last one was taken
  uint64_t sq_center;
  uint32_t sq_rate;
  double sq_t0;                       //data time of the first one
  float sq_power[16384];
  float sq_acc[16384];

  //scanner list edited from the web (mirrors trunk_lcn_freq via scan apply)
  long scan_list[1024];
  int scan_count;

  //console log ring (text lines pushed to subscribers)
  spectrum_frame sf;
  float sf_power[16384];

  //auto key-hunt (DMR Basic Privacy): match ciphered frames against the AMBE+2 silence frame
  int auto_key;         //enabled
  int ak_locked;        //a key was found and applied
  int ak_found;         //key confirmed by the decoder tap, applied on the next poll
  int ak_cand;          //key the last silence match pointed at
  int ak_hits;          //silence frames that pointed at it
  unsigned long ak_checked; //ciphered BP voice frames examined
  int ak_pdu;           //the key came from a packet data header (web_offer_bp_key)

  char bind[128];
  int port;
  char password[256];
} W;

//----------------------------------------------------------------------------
// Small helpers
//----------------------------------------------------------------------------

static void web_log (const char * fmt, ...)
{
  char line[1024];
  va_list ap;
  va_start (ap, fmt);
  vsnprintf (line, sizeof(line), fmt, ap);
  va_end (ap);
  web_broadcast (WEB_KIND_CONSOLE, WS_OP_TEXT, line, strlen (line), WEB_SUB_CONSOLE);
}

//the result of an action, for the line under its button in the browser that asked; freq is where the
//action tuned, for the page's frequency box (0: it didn't)
static void cmd_reply_tuned (int client, const char * what, int ok, long long freq, const char * msg)
{
  jb b; jb_init (&b);
  jb_obj (&b, NULL);
  jb_str (&b, "type", "result");
  jb_str (&b, "for", what);
  jb_bool (&b, "ok", ok);
  jb_str (&b, "msg", msg);
  if (freq > 0) jb_int (&b, "freq", freq);
  jb_obj_end (&b);
  web_send (client, WEB_KIND_CTRL, WS_OP_TEXT, b.buf, b.len);
  jb_free (&b);
}

static void cmd_reply (int client, const char * what, int ok, const char * msg)
{
  cmd_reply_tuned (client, what, ok, 0, msg);
}

//...and in the log too
static void cmd_vresult (int client, const char * what, int ok, long long freq, const char * fmt, va_list ap)
{
  char msg[1024];
  vsnprintf (msg, sizeof(msg), fmt, ap);
  web_log ("%s", msg);
  cmd_reply_tuned (client, what, ok, freq, msg);
}

static void __attribute__ ((format (printf, 4, 5))) cmd_result (int client, const char * what, int ok, const char * fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  cmd_vresult (client, what, ok, 0, fmt, ap);
  va_end (ap);
}

static void __attribute__ ((format (printf, 4, 5))) cmd_result_tuned (int client, const char * what, long long freq, const char * fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  cmd_vresult (client, what, 1, freq, fmt, ap);
  va_end (ap);
}

//the live decoder frequency the dongle / rig is parked on
static long current_freq (dsd_opts * opts)
{
  return (long)opts->rtlsdr_center_freq;
}

static void do_tune (dsd_opts * opts, dsd_state * state, long freq)
{
  if (freq <= 0) return;
  if (opts->use_rigctl == 1)
  {
    if (opts->setmod_bw != 0) SetModulation (opts->rigctl_sockfd, opts->setmod_bw);
    SetFreq (opts->rigctl_sockfd, freq);
  }
#ifdef USE_RTLSDR
  if (opts->audio_in_type == 3) rtl_dev_tune (opts, freq);
#endif
  opts->rtlsdr_center_freq = (uint32_t)freq;
  state->last_cc_sync_time = time (NULL);
  web_analog_retuned (opts); //the tone of the last channel is not this one's
  //auto-tune and the peak steps only read spectra from after this: one from before a retune by hand
  //would take the dongle back to a carrier near where it was
  W.last_tune = spectrum_now ();
  W.at_lock = 0;
  W.at_sum.frames = W.pk_sum.frames = 0;
}

//----------------------------------------------------------------------------
// Decoder mode selection (mirrors the ncurses menu choices)
//----------------------------------------------------------------------------

static void mode_common (dsd_opts * opts, dsd_state * state)
{
  opts->frame_dstar = 0; opts->frame_x2tdma = 0; opts->frame_p25p1 = 0;
  opts->frame_p25p2 = 0; opts->frame_nxdn48 = 0; opts->frame_nxdn96 = 0;
  opts->frame_dmr = 0; opts->frame_dpmr = 0; opts->frame_provoice = 0;
  opts->frame_ysf = 0; opts->frame_m17 = 0;
  opts->mod_c4fm = 1; opts->mod_qpsk = 0; opts->mod_gfsk = 0;
  state->rf_mod = 0; opts->dmr_stereo = 0; state->dmr_stereo = 0; opts->dmr_mono = 0;
  state->samplesPerSymbol = 10; state->symbolCenter = 4;
  opts->pulse_digi_rate_out = 8000;
  opts->analog_only = 0;                       //a -fA start can switch to digital decoders
  opts->use_cosine_filter = W.cosine_default;  //M17 turns the RRC filter off, the rest want it back
  opts->ssize = 128; opts->msize = 1024;       //startup defaults, only P25p1 uses the short ones (as -f1)
  W.wfm = 0;
}

static void set_mode (dsd_opts * opts, dsd_state * state, const char * m)
{
  if (!m) return;
  if (!strcmp (m, "auto") || !strcmp (m, "AUTO"))
  {
    mode_common (opts, state);
    opts->frame_dstar = 1; opts->frame_x2tdma = 1; opts->frame_p25p1 = 1;
    opts->frame_p25p2 = 1; opts->frame_dmr = 1; opts->frame_ysf = 1;
    opts->dmr_stereo = 1; opts->pulse_digi_out_channels = 2;
    sprintf (opts->output_name, "AUTO");
  }
  else if (!strcmp (m, "tdma"))
  {
    mode_common (opts, state);
    opts->frame_p25p1 = 1; opts->frame_p25p2 = 1; opts->frame_dmr = 1;
    opts->dmr_stereo = 1; opts->pulse_digi_out_channels = 2;
    sprintf (opts->output_name, "TDMA");
  }
  else if (!strcmp (m, "p25p1"))
  {
    mode_common (opts, state);
    opts->frame_p25p1 = 1; opts->pulse_digi_out_channels = 1;
    opts->ssize = 36; opts->msize = 15;
    sprintf (opts->output_name, "P25p1");
  }
  else if (!strcmp (m, "p25p2"))
  {
    mode_common (opts, state);
    opts->frame_p25p2 = 1; opts->dmr_stereo = 1; opts->pulse_digi_out_channels = 2;
    state->samplesPerSymbol = 8; state->symbolCenter = 3;
    sprintf (opts->output_name, "P25p2");
  }
  else if (!strcmp (m, "dmr"))
  {
    mode_common (opts, state);
    opts->frame_dmr = 1; opts->dmr_stereo = 1; opts->pulse_digi_out_channels = 2;
    sprintf (opts->output_name, "DMR");
  }
  else if (!strcmp (m, "nxdn48"))
  {
    mode_common (opts, state);
    opts->frame_nxdn48 = 1; opts->pulse_digi_out_channels = 1;
    state->samplesPerSymbol = 20; state->symbolCenter = 10;
    sprintf (opts->output_name, "NXDN48");
  }
  else if (!strcmp (m, "nxdn96"))
  {
    mode_common (opts, state);
    opts->frame_nxdn96 = 1; opts->pulse_digi_out_channels = 1;
    sprintf (opts->output_name, "NXDN96");
  }
  else if (!strcmp (m, "dpmr"))
  {
    mode_common (opts, state);
    opts->frame_dpmr = 1; opts->pulse_digi_out_channels = 1;
    state->samplesPerSymbol = 20; state->symbolCenter = 10;
    sprintf (opts->output_name, "dPMR");
  }
  else if (!strcmp (m, "ysf"))
  {
    mode_common (opts, state);
    opts->frame_ysf = 1; opts->pulse_digi_out_channels = 1;
    sprintf (opts->output_name, "YSF");
  }
  else if (!strcmp (m, "dstar"))
  {
    mode_common (opts, state);
    opts->frame_dstar = 1; opts->pulse_digi_out_channels = 1;
    sprintf (opts->output_name, "DSTAR");
  }
  else if (!strcmp (m, "m17"))
  {
    mode_common (opts, state);
    opts->frame_m17 = 1; opts->pulse_digi_out_channels = 1;
    opts->use_cosine_filter = 0;
    sprintf (opts->output_name, "M17");
  }
  else if (!strcmp (m, "provoice"))
  {
    mode_common (opts, state);
    opts->frame_provoice = 1; opts->mod_c4fm = 0; opts->mod_gfsk = 1;
    state->rf_mod = 2; state->samplesPerSymbol = 5; state->symbolCenter = 2;
    opts->pulse_digi_out_channels = 1; //the RTL bandwidth stays as set (24 kHz suits ProVoice)
    state->ea_mode = -1; //back to the startup default after "edacs"
    sprintf (opts->output_name, "EDACS/PV");
  }
  else if (!strcmp (m, "edacs"))
  {
    mode_common (opts, state);
    opts->frame_provoice = 1; opts->mod_c4fm = 0; opts->mod_gfsk = 1;
    state->rf_mod = 2; state->samplesPerSymbol = 5; state->symbolCenter = 2;
    opts->pulse_digi_out_channels = 1;
    state->ea_mode = 1; state->esk_mask = 0;
    sprintf (opts->output_name, "EDACS/PV");
  }
  else if (!strcmp (m, "analog"))
  {
    //like -fA: no digital decoder at all, update_analog turns the passthrough on
    mode_common (opts, state);
    opts->pulse_digi_out_channels = 1;
    sprintf (opts->output_name, "Analog Monitor");
  }
  else if (!strcmp (m, "wfm"))
  {
    //no digital decoder and no narrowband monitor: dsd_web_wfm.c plays the station (apply_mode starts it)
    mode_common (opts, state);
    opts->pulse_digi_out_channels = 1;
    W.wfm = 1;
    sprintf (opts->output_name, "Broadcast FM");
  }

  //P25p1's ring buffers are shorter (36 and 15). An index left past the new end never wraps,
  //because getFrameSync only wraps it on ==, so its writes run off sbuf through the rest of
  //dsd_state until samplesPerSymbol is hit and getSymbol divides by zero
  if (state->sidx >= opts->ssize) state->sidx = 0;
  if (state->midx >= opts->msize) state->midx = 0;
}

int web_mode_valid (const char * key)
{
  if (!key || !key[0]) return 1; //keep current
  for (int i = 0; web_modes[i]; i++)
    if (!strcmp (web_modes[i], key)) return 1;
  return 0;
}

//AUTO frame detection (P25p1/DMR/YSF/D-STAR/X2-TDMA at once)
static int mode_is_auto (dsd_opts * opts)
{
  return opts->frame_dstar && opts->frame_x2tdma && opts->frame_p25p1 && opts->frame_dmr && opts->frame_ysf
      && !opts->frame_nxdn48 && !opts->frame_nxdn96 && !opts->frame_dpmr && !opts->frame_m17 && !opts->frame_provoice;
}

//no digital decoder enabled at all (-fA / "analog")
static int mode_is_analog (dsd_opts * opts)
{
  return !opts->frame_dstar && !opts->frame_x2tdma && !opts->frame_p25p1 && !opts->frame_p25p2 && !opts->frame_dmr
      && !opts->frame_ysf && !opts->frame_nxdn48 && !opts->frame_nxdn96 && !opts->frame_dpmr && !opts->frame_m17
      && !opts->frame_provoice;
}

//the web decoder key matching the current frame settings (however they were set), "" if none fits
static const char * mode_key (dsd_opts * opts, dsd_state * state)
{
  if (W.wfm) return "wfm";
  if (opts->frame_provoice) return state->ea_mode == 1 ? "edacs" : "provoice";
  if (opts->frame_m17) return "m17";
  if (opts->frame_nxdn48) return "nxdn48";
  if (opts->frame_nxdn96) return "nxdn96";
  if (opts->frame_dpmr) return "dpmr";
  if (mode_is_auto (opts)) return "auto";
  if (mode_is_analog (opts)) return "analog";
  if (opts->frame_p25p1 && opts->frame_p25p2 && opts->frame_dmr && !opts->frame_dstar) return "tdma";
  int n = opts->frame_p25p1 + opts->frame_p25p2 + opts->frame_dmr + opts->frame_ysf + opts->frame_dstar + opts->frame_x2tdma;
  if (n != 1) return "";
  if (opts->frame_p25p1) return "p25p1";
  if (opts->frame_p25p2) return "p25p2";
  if (opts->frame_dmr) return "dmr";
  if (opts->frame_ysf) return "ysf";
  if (opts->frame_dstar) return "dstar";
  return "";
}

//----------------------------------------------------------------------------
// Audio devices and the analog (non digital) passthrough
//----------------------------------------------------------------------------

//is there a signal on the channel? RF power on RTL input, audio RMS otherwise (only measured while monitoring)
static int channel_active (dsd_opts * opts)
{
  if (opts->audio_in_type != 3 && opts->monitor_input_audio == 0) return 1; //no measurement, assume a signal
  return opts->rtl_rms > opts->rtl_squelch_level;
}

//analog passthrough is wanted for the Monitor toggle, the Analog decoder, and in AUTO / auto-decode
//while the analog fallback is on -- but never while trunking, where it would hold on any carrier
//and stop the control channel hunt
static int analog_wanted (dsd_opts * opts)
{
  //the carriers the band scan probes would just buzz; an analog find it holds on plays
  if (W.bs_state != BS_OFF) return (W.bs_state == BS_FOUND || W.bs_state == BS_FIXED) && W.bs_analog;
  if (W.wfm) return 0; //it would play the broadcast station through the narrowband demodulator
  if (W.user_monitor || mode_is_analog (opts)) return 1;
  return W.auto_analog && opts->p25_trunk == 0 && (W.auto_decode || mode_is_auto (opts));
}

//the 48 kHz analog output only opens at startup for -8 / ProVoice, open it on demand
static void ensure_analog_out (dsd_opts * opts, dsd_state * state)
{
  if (opts->audio_out == 1 && opts->audio_out_type == 0 && opts->pulse_raw_dev_out == NULL)
    openPulseOutput (opts); //only opens the streams that are missing
  if (opts->audio_out_type == 8 && opts->udp_sockfdA == 0 && !W.udpa_tried)
  {
    W.udpa_tried = 1;
    if (udp_socket_connectA (opts, state) < 0)
    {
      opts->udp_sockfdA = 0;
      web_log ("Unable to open the UDP analog audio output (port %d).", opts->udp_portno + 2);
    }
  }
}

static void update_analog (dsd_opts * opts, dsd_state * state)
{
  opts->monitor_input_audio = analog_wanted (opts);
  if (opts->monitor_input_audio || opts->frame_provoice) ensure_analog_out (opts, state);
}

//the digital output is opened for a fixed channel count and rate, a decoder switch that changes
//them has to reopen it (as the ncurses menu does), otherwise mono voice plays at double speed
static void reopen_audio (dsd_opts * opts, int old_ch, int old_rate)
{
  if (opts->audio_out == 0) return;
  int changed = old_ch != opts->pulse_digi_out_channels || old_rate != opts->pulse_digi_rate_out;
  if (opts->audio_out_type == 0)
  {
    if (changed && opts->pulse_digi_dev_out != NULL)
    {
      pa_simple_free (opts->pulse_digi_dev_out);
      opts->pulse_digi_dev_out = NULL;
    }
    openPulseOutput (opts); //also opens the digital stream after a -fA start
  }
#ifndef __APPLE__
  else if (changed && (opts->audio_out_type == 2 || opts->audio_out_type == 5))
  {
    close (opts->audio_out_fd);
    openOSSOutput (opts);
  }
#endif
}

//switch decoder, keeping the audio devices and the analog passthrough in step
static void apply_mode (dsd_opts * opts, dsd_state * state, const char * m)
{
  int ch = opts->pulse_digi_out_channels, rate = opts->pulse_digi_rate_out;
  set_mode (opts, state, m);
  noCarrier (opts, state);
  reopen_audio (opts, ch, rate);
  update_analog (opts, state);
  if (W.wfm) wfm_start (); else wfm_stop ();
}

static void hold_start (sync_hold * h, double now)
{
  memset (h, 0, sizeof(*h));
  h->since = h->win_t = now;
  h->win_frames = W.frames;
  h->win_good = W.good;
}

//a sync only counts once it holds. The short sync words (M17, dPMR, NXDN) chain false syncs on
//noise or on any other signal over the squelch, and the chain can go on indefinitely: the carrier
//only drops after 1800 symbols without a sync, and M17's 8 symbol signs match about every 50 ms.
//So those are judged on 2 s windows by their frame rate: a real signal brings a frame every
//40-80 ms. M17 frames also have to pass the LICH Golay check: a false chain on noise brings ~10
//frames a second of which ~14 % pass (about 3 a window; 15 happens with p ~ 3e-7), a real stream
//25 a second, still 38 % passing at a 10 % bit error rate
#define HOLD_WIN 2.0
static int hold_ok (dsd_opts * opts, sync_hold * h, double now)
{
  if (!(opts->frame_m17 || opts->frame_dpmr || opts->frame_nxdn48 || opts->frame_nxdn96))
    return now - h->since >= 1.5;
  web_analog_info an;
  web_analog_get (&an);
  if (an.tone[0])
  {
    //CTCSS or DCS on the channel: analog FM, whatever syncs on it. The window starts again after it
    //(over a longer one, NXDN's and dPMR's few false syncs would add up to a frame rate)
    h->win_t = now;
    h->win_frames = W.frames;
    h->win_good = W.good;
    return h->trusted = 0;
  }
  if (now - h->win_t >= HOLD_WIN)
  {
    unsigned long fr = W.frames - h->win_frames, gd = W.good - h->win_good;
    h->trusted = opts->frame_m17 ? gd >= 15 && 3 * gd >= fr : fr >= 8;
    h->ever |= h->trusted;
    h->win_t = now;
    h->win_frames = W.frames;
    h->win_good = W.good;
  }
  return h->trusted;
}

//a sync that hasn't passed a window in twice that time is a false chain: carry on as without one
static int hold_stale (const sync_hold * h, double now)
{
  return !h->ever && now - h->since >= 2 * HOLD_WIN;
}

static void set_modulation (dsd_opts * opts, dsd_state * state, const char * m)
{
  if (!strcmp (m, "c4fm")) { opts->mod_c4fm = 1; opts->mod_qpsk = 0; opts->mod_gfsk = 0; state->rf_mod = 0; }
  else if (!strcmp (m, "qpsk")) { opts->mod_c4fm = 0; opts->mod_qpsk = 1; opts->mod_gfsk = 0; state->rf_mod = 1; }
  else if (!strcmp (m, "gfsk")) { opts->mod_c4fm = 0; opts->mod_qpsk = 0; opts->mod_gfsk = 1; state->rf_mod = 2; }
}

//----------------------------------------------------------------------------
// Auto decode control, channel changes and bookmarks
//----------------------------------------------------------------------------

//the sync detector heard a protocol: 1 the decoder was switched to one that takes it, 0 the decoder
//as set takes it already, -1 no decoder takes it as set (its polarity, logged)
static int follow_find (dsd_opts * opts, dsd_state * state, const web_detect_info * d, const char * who)
{
  if (!web_detect_polarity_ok (opts, d))
  {
    if (!strcmp (d->key, "m17")) web_log ("%s: M17 heard inverted, which DSD-FME doesn't decode.", who);
    else web_log ("%s: %s heard %s; switch Inverted %s (Decode) to decode it.", who, d->name,
                  d->inverted ? "inverted" : "upright", d->inverted ? "on" : "off");
    return -1;
  }
  if (web_detect_covered (opts, state, d->fam)) return 0;
  apply_mode (opts, state, d->key);
  web_log ("%s: %s sync heard, switching to %s.", who, d->name, opts->output_name);
  return 1;
}

//listen again from scratch; a new channel always starts at AUTO since it covers the common modes
static void ad_restart (dsd_opts * opts, dsd_state * state, int from_auto)
{
  W.ad_analog = 0;
  W.ad_locked = 0;
  W.ad_quiet = 0;
  W.ad_try = -1;
  W.ad_reject = 0;
  W.ad_hold.since = 0;
  web_detect_reset ();
  if (from_auto && !mode_is_auto (opts)) apply_mode (opts, state, "auto");
}

static void ad_enable (dsd_opts * opts, dsd_state * state, int on)
{
  if (on == W.auto_decode) return;
  W.auto_decode = on;
  if (on) ad_restart (opts, state, 0);
  update_analog (opts, state);
  web_log ("Auto-decode %s", on ? "enabled" : "disabled");
}

//decoder chosen from the dropdown or a bookmark; "autodecode" hands the channel to auto-decode.
//Returns 0, or -1 when the input can't do it (broadcast FM needs the RTL's IQ)
static int select_decoder (dsd_opts * opts, dsd_state * state, const char * key)
{
  if (!key || !key[0] || !web_mode_valid (key)) return 0;
  if (!strcmp (key, "autodecode")) { ad_enable (opts, state, 1); return 0; }
  if (!strcmp (key, "wfm") && opts->audio_in_type != 3) return -1;
  if (W.auto_decode)
  {
    W.auto_decode = 0;
    web_log ("Auto-decode off (decoder chosen manually).");
  }
  apply_mode (opts, state, key);
  web_log ("Decoder: %s", opts->output_name);
  return 0;
}

//move to a new channel (auto-tune's small nudges use do_tune and keep the probe going); quiet: without
//the log line, for a seek's hops
static void retune_quiet (dsd_opts * opts, dsd_state * state, long freq)
{
  do_tune (opts, state, freq);
  noCarrier (opts, state);
  web_act_retuned ();
  if (W.auto_decode) ad_restart (opts, state, 1);
}

static void retune (dsd_opts * opts, dsd_state * state, long freq)
{
  retune_quiet (opts, state, freq);
  web_log ("Tuned to %.6f MHz", freq / 1e6);
}

//Previous / Next steps not made yet and a running seek: dropped when the receiver is tuned some other
//way, or a scan or trunking starts (they would stop it)
static void peak_cancel (void)
{
  W.pk_steps = 0;
  W.sk_dir = 0;
}

static void tune_bookmark (dsd_opts * opts, dsd_state * state, const web_bookmark * bm)
{
  if (select_decoder (opts, state, bm->mode) < 0)
    web_log ("Bookmark %s: broadcast FM needs IQ from the RTL-SDR (-i rtl or -i rtltcp), the decoder stays as it is.", bm->name);
  retune (opts, state, (long)bm->freq);
  if (bm->mod[0]) set_modulation (opts, state, bm->mod);
  web_log ("Bookmark: %s", bm->name);
}

//----------------------------------------------------------------------------
// Band scan: sweep the RTL over frequency ranges one capture window at a time,
// pick the narrowband carriers out of the spectrum, try each with the digital
// decoders, and stop on (and bookmark) the first one that locks. Carriers no
// decoder locks on (analog, paging, unsupported digital) are left alone for a
// while, so later passes only spend time on new activity.
//----------------------------------------------------------------------------

//k-th smallest value (quickselect, reorders a)
static float select_kth (float * a, int n, int k)
{
  int lo = 0, hi = n - 1;
  while (lo < hi)
  {
    float pivot = a[(lo + hi) / 2];
    int i = lo, j = hi;
    while (i <= j)
    {
      while (a[i] < pivot) i++;
      while (a[j] > pivot) j--;
      if (i <= j) { float t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
    }
    if (k <= j) hi = j;
    else if (k >= i) lo = i;
    else break;
  }
  return a[k];
}

//narrowband carriers whose center is in [flo, fhi], strongest first. dc 0: p holds spectra of a band
//scan window, tuned between channels, and anything within 2 kHz of the tuned frequency is the IQ
//conversion's DC tone; dc > 0: p sums dc spectra of a tuning that may sit on a carrier, which counts,
//and the tone (spectrum_dc_power) is taken off instead
static int bs_find_peaks (const float * p, int n, long long center, uint32_t rate, long long flo, long long fhi,
                          float thr_db, int dc, bs_peak * out, int max)
{
  static float sm[16384], tmp[16384], ped[4096], q[16384];
  if (n < 64 || n > 16384 || rate == 0) return 0;
  double hz = (double)rate / n;
  if (dc > 0)
  {
    memcpy (q, p, sizeof(float) * n);
    for (int k = -3; k <= 3; k++)
    {
      float v = q[n / 2 + k] - (float)(dc * spectrum_dc_power (k));
      q[n / 2 + k] = v > 0 ? v : 0;
    }
    p = q;
  }

  //~1.5 kHz smoothing evens out noise and the ripple on top of 4FSK carriers
  int h = (int)(750.0 / hz);
  for (int i = 0; i < n; i++)
  {
    double s = 0;
    int c = 0;
    for (int j = i - h; j <= i + h; j++)
      if (j >= 0 && j < n) { s += p[j]; c++; }
    sm[i] = (float)(s / c);
  }
  memcpy (tmp, sm, sizeof(float) * n);
  float nf = select_kth (tmp, n, n / 2); //noise floor: median bin
  if (!(nf > 0)) return 0;
  float thr = nf * powf (10.0f, thr_db / 10.0f);
  int sep = (int)(6250.0 / hz); //at most one carrier per 6.25 kHz
  if (sep < 1) sep = 1;
  int top = (int)(1500.0 / hz); //dc > 0: the highest point within 1.5 kHz...
  if (top < 1) top = 1;

  //only -15%..+45% of the span around the tuned frequency: the left quarter is the top of the
  //capture wrapped around, and the capture edges (-25% / +75%) roll off
  int lo = (int)(n / 2 + (flo - center) / hz), hi = (int)(n / 2 + (fhi - center) / hz) + 1;
  if (lo < n / 2 - (int)(0.15 * n)) lo = n / 2 - (int)(0.15 * n);
  if (hi > n / 2 + (int)(0.45 * n)) hi = n / 2 + (int)(0.45 * n);

  int k = 0;
  for (int i = lo; i < hi && k < max; i++)
  {
    if (sm[i] < thr) continue;
    int peak = 1, reach = dc > 0 ? top : sep;
    for (int j = i - reach; j <= i + reach && peak; j++)
      if (j >= 0 && j < n && j != i && (sm[j] > sm[i] || (sm[j] == sm[i] && j < i))) peak = 0;
    //...and a dip of 3 dB or more down to anything higher within 6.25 kHz: a carrier on a 6.25 kHz
    //channel counts next to a stronger one, a lump on the side of a carrier doesn't
    for (int side = -1; side <= 1 && peak && dc > 0; side += 2)
    {
      float low = sm[i];
      for (int j = i + side; j >= 0 && j < n && abs (j - i) <= sep; j += side)
      {
        if (sm[j] < low) low = sm[j];
        if (sm[j] > sm[i]) { if (low > sm[i] * 0.5f) peak = 0; break; }
      }
    }
    if (!peak) continue;

    //-6 dB extent, stopping where the slope turns back up into a neighbor
    float edge = sm[i] * 0.25f;
    int a = i, b = i;
    while (a > 0 && sm[a-1] > edge && sm[a-1] <= sm[a] * 1.05f) a--;
    while (b < n - 1 && sm[b+1] > edge && sm[b+1] <= sm[b] * 1.05f) b++;
    int width = (int)((b - a + 1) * hz);
    if (width < 2500 || width > 40000) continue; //spurs and DC are narrower, broadcast and wideband data wider

    //stand clear of the surroundings (median, so an active neighbor channel doesn't count):
    //the lumps on top of a wideband signal like broadcast FM don't
    int w10 = (int)(10000.0 / hz), w50 = (int)(50000.0 / hz), np = 0;
    for (int j = i - w50; j <= i + w50 && np < 4096; j++)
      if (j >= 0 && j < n && abs (j - i) > w10) ped[np++] = sm[j];
    if (np && sm[i] < 4.0f * select_kth (ped, np, np / 2)) continue;

    //an RTL image sits mirrored around the hardware DC (+rate/4 on this display), far under the real carrier
    int m = (3 * n / 2 - i) % n;
    if (sm[m] > sm[i] * 100.0f) continue;

    double s = 0, sf = 0;
    for (int j = a; j <= b; j++) { s += p[j]; sf += (double)p[j] * j; }
    long long f = center + llround ((sf / s - n / 2.0) * hz);
    if (f < flo || f > fhi) continue;
    //DC tones: the IQ conversion leaves one right at the tuned frequency (band scan windows are
    //tuned between channels for that reason), and the dongle has its own at its center, +rate/4
    if ((dc == 0 && llabs (f - center) < 2000) || llabs (f - (center + (long long)rate / 4)) < 2000) continue;
    out[k].freq = f;
    out[k].snr = 10.0f * log10f (sm[i] / nf);
    out[k].width = width;
    k++;
  }
  for (int i = 1; i < k; i++)
    for (int j = i; j > 0 && out[j].snr > out[j-1].snr; j--)
    {
      bs_peak t = out[j]; out[j] = out[j-1]; out[j-1] = t;
    }
  return k;
}

//level at the tuned carrier in dB over the noise floor from the newest spectrum, -999 until a fresh one
static float bs_center_snr (void)
{
  static float tmp[16384];
  static uint64_t seq;
  static float last = -999;
  W.sf.power = W.sf_power;
  if (!spectrum_copy_latest (&W.sf, 16384) || W.sf.start_time < W.bs_t + BS_SETTLE) return -999;
  if (W.sf.seq == seq) return last;
  seq = W.sf.seq;
  int n = W.sf.bins;
  double hz = (double)W.sf.rate / n;
  int h = (int)(1500.0 / hz);
  double s = 0;
  for (int i = n / 2 - h; i <= n / 2 + h; i++) s += W.sf.power[i];
  memcpy (tmp, W.sf.power, sizeof(float) * n);
  float nf = select_kth (tmp, n, n / 2);
  last = nf > 0 ? 10.0f * log10f ((float)(s / (2 * h + 1)) / nf) : -999;
  return last;
}

//power in the 6 kHz around bin m of the spectrum bs_center_snr fetched last, 0 outside it
static double bs_band_power (int m)
{
  int n = W.sf.bins, h = (int)(3000.0 / ((double)W.sf.rate / n));
  if (h < 1) h = 1;
  if (m - h < 0 || m + h >= n) return 0;
  double s = 0;
  for (int k = m - h; k <= m + h; k++) s += W.sf.power[k];
  return s;
}

//the strongest carrier 9-40 kHz either side of the tuned one, in dB over the tuned one (6 kHz
//each, which takes in most of a narrowband FM signal); -999 until a fresh spectrum
static float bs_neighbor_db (void)
{
  if (W.sf.bins < 64 || W.sf.start_time < W.bs_t + BS_SETTLE) return -999;
  int n = W.sf.bins;
  double hz = (double)W.sf.rate / n, c = bs_band_power (n / 2), best = 0;
  int lo = (int)(9000.0 / hz), hi = (int)(40000.0 / hz);
  for (int side = -1; side <= 1; side += 2)
    for (int o = lo; o <= hi; o++)
    {
      double s = bs_band_power (n / 2 + side * o);
      if (s > best) best = s;
    }
  return c > 0 && best > 0 ? 10.0f * log10f ((float)(best / c)) : -999;
}

//dB the carrier at freq stands over the tuned one now, -999 when not in the clean part of the
//capture (-15 %..+45 % of the span, as the peak finder) or no fresh spectrum
static float bs_level_at (long long freq, long long tuned)
{
  if (W.sf.bins < 64 || W.sf.start_time < W.bs_t + BS_SETTLE || W.sf.rate == 0) return -999;
  int n = W.sf.bins;
  double hz = (double)W.sf.rate / n, off = (double)(freq - tuned);
  if (off < -0.15 * W.sf.rate || off > 0.45 * W.sf.rate) return -999;
  double c = bs_band_power (n / 2), s = bs_band_power (n / 2 + (int)llround (off / hz));
  return c > 0 && s > 0 ? 10.0f * log10f ((float)(s / c)) : -999;
}

static int bs_skipped (long long f, double now)
{
  for (int i = 0; i < W.bs_nskip; i++)
    if (llabs (W.bs_skip_f[i] - f) < 3000 && now - W.bs_skip_t[i] < BS_SKIP_SECS) return 1;
  return 0;
}

//[lo, hi] lies wholly inside one user exclusion
static int bs_excluded (long long lo, long long hi)
{
  for (int i = 0; i < W.bs_nex; i++)
    if (lo >= W.bs_ex_lo[i] && hi <= W.bs_ex_hi[i]) return 1;
  return 0;
}

static void bs_skip_add (long long f, double now)
{
  int slot = -1;
  for (int i = 0; i < W.bs_nskip && slot < 0; i++)
    if (llabs (W.bs_skip_f[i] - f) < 3000) slot = i; //same channel again
  if (slot < 0 && W.bs_nskip < BS_MAX_SKIP) slot = W.bs_nskip++;
  if (slot < 0)                                      //list full: reuse the oldest entry
  {
    slot = 0;
    for (int i = 1; i < W.bs_nskip; i++)
      if (W.bs_skip_t[i] < W.bs_skip_t[slot]) slot = i;
  }
  W.bs_skip_f[slot] = f;
  W.bs_skip_t[slot] = now;
}

//decoder key for what actually locked (AUTO tells the protocols apart by sync type)
static const char * bs_sync_key (dsd_opts * opts, dsd_state * state, int st)
{
  if (st == 0 || st == 1) return "p25p1";
  if (st == 35 || st == 36) return "p25p2";
  if ((st >= 10 && st <= 13) || (st >= 32 && st <= 34)) return "dmr";
  if (st == 30 || st == 31) return "ysf";
  if (st == 6 || st == 7 || st == 18 || st == 19) return "dstar";
  if (st == 8 || st == 9 || st == 16 || st == 17 || st == 86 || st == 87 || st == 98 || st == 99) return "m17";
  if (st >= 20 && st <= 27) return "dpmr";
  return mode_key (opts, state); //NXDN48/96, ProVoice/EDACS, X2-TDMA: the decoder that is running
}

//callsign style field without the padding
static void bs_trim (char * out, size_t n, const char * in)
{
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < n; i++)
    if ((unsigned char)in[i] > ' ' || (o && in[i] == ' ')) out[o++] = in[i];
  while (o && out[o-1] == ' ') o--;
  out[o] = 0;
}

//a new carrier is likely a different system: forget the ids learned on the last one
static void bs_forget_ids (dsd_state * state)
{
  state->dmr_color_code = 16;
  state->dmr_is_ras = 0;
  state->nxdn_last_ran = -1;
  state->dpmr_color_code = -1;
  state->edacs_site_id = 0;
  if (!state->p2_hardset) { state->p2_wacn = 0; state->p2_sysid = 0; }
  state->ysf_src[0] = 0;
  state->dstar_src[0] = 0;
  state->m17_src_str[0] = 0;
}

//bookmark name from what the decoder has seen on the locked carrier
static void bs_describe (dsd_opts * opts, dsd_state * state)
{
  char id[64] = "", call[48];
  const char * key = bs_sync_key (opts, state, W.bs_lock_sync);
  const char * sys = opts->output_name;
  if (!strcmp (key, "dmr"))
  {
    sys = "DMR";
    if (state->dmr_color_code < 16) snprintf (id, sizeof(id), "CC%u", state->dmr_color_code);
  }
  else if (!strcmp (key, "p25p1") || !strcmp (key, "p25p2"))
  {
    sys = key[3] == '2' ? "P25p2" : "P25";
    if (state->p2_sysid) snprintf (id, sizeof(id), "WACN %llX SYS %llX", state->p2_wacn, state->p2_sysid);
    else if (state->nac) snprintf (id, sizeof(id), "NAC %03X", state->nac);
  }
  else if (!strcmp (key, "nxdn48") || !strcmp (key, "nxdn96"))
  {
    sys = key[4] == '4' ? "NXDN48" : "NXDN96";
    if (state->nxdn_last_ran < 64) snprintf (id, sizeof(id), "RAN %u", state->nxdn_last_ran);
  }
  else if (!strcmp (key, "dpmr"))
  {
    sys = "dPMR";
    if (state->dpmr_color_code >= 0) snprintf (id, sizeof(id), "CC %d", state->dpmr_color_code);
  }
  else if (!strcmp (key, "ysf")) { sys = "YSF"; bs_trim (id, sizeof(id), state->ysf_src); }
  else if (!strcmp (key, "dstar")) { sys = "D-STAR"; bs_trim (id, sizeof(id), state->dstar_src); }
  else if (!strcmp (key, "m17"))
  {
    sys = "M17";
    bs_trim (call, sizeof(call), state->m17_src_str); //only set once the LSF decodes, CAN comes with it
    if (call[0]) snprintf (id, sizeof(id), "CAN %u %s", state->m17_can, call);
  }
  else if (!strcmp (key, "provoice") || !strcmp (key, "edacs"))
  {
    sys = state->ea_mode == 1 ? "EDACS EA" : "ProVoice/EDACS";
    if (state->edacs_site_id) snprintf (id, sizeof(id), "site %llu", state->edacs_site_id);
  }
  else if (W.bs_lock_sync >= 0 && W.bs_lock_sync <= 40) sys = SyncTypes[W.bs_lock_sync];
  snprintf (W.bs_desc, sizeof(W.bs_desc), "%s%s%s", sys, id[0] ? " " : "", id);
}

static void bs_save (dsd_opts * opts, dsd_state * state)
{
  bs_peak * pk = &W.bs_peaks[W.bs_peak_idx];
  web_bookmark bm;
  memset (&bm, 0, sizeof(bm));
  //land on the 6.25 kHz channel raster when the measurement is that close, otherwise keep what decoded
  long long ch = llround (pk->freq / 6250.0) * 6250;
  bm.freq = llabs (ch - pk->freq) <= 1000 ? ch : llround (pk->freq / 100.0) * 100;
  snprintf (bm.name, sizeof(bm.name), "%s", W.bs_desc);
  snprintf (bm.group, sizeof(bm.group), "Band scan");
  snprintf (bm.mode, sizeof(bm.mode), "%s", W.bs_analog ? "analog" : bs_sync_key (opts, state, W.bs_lock_sync));
  int existed = bm_near (bm.freq, 2500);
  int id = bm_add (&bm);
  W.bs_found++;
  if (W.bs_analog && W.bs_nan < (int)(sizeof(W.bs_an) / sizeof(W.bs_an[0])))
  {
    W.bs_an[W.bs_nan].freq = bm.freq;
    snprintf (W.bs_an[W.bs_nan].tone, sizeof(W.bs_an[0].tone), "%s", W.bs_tone);
    W.bs_nan++;
  }
  W.bs_last_freq = bm.freq;
  snprintf (W.bs_last_name, sizeof(W.bs_last_name), "%s", W.bs_desc);
  if (existed) web_log ("Band scan: %s on %.6f MHz (already bookmarked).", W.bs_desc, bm.freq / 1e6);
  else if (id) web_log ("Band scan: found %s on %.6f MHz, bookmarked.", W.bs_desc, bm.freq / 1e6);
  else web_log ("Band scan: found %s on %.6f MHz, but the bookmark list is full.", W.bs_desc, bm.freq / 1e6);
}

static int bs_windows (int r)
{
  long long w = W.bs_hi[r] - W.bs_lo[r];
  int n = (int)((w + W.bs_span - 1) / W.bs_span);
  return n < 1 ? 1 : n;
}

//edges of the current window
static void bs_window (long long * plo, long long * phi)
{
  long long lo = W.bs_lo[W.bs_range], hi = W.bs_hi[W.bs_range];
  double step = (double)(hi - lo) / W.bs_win_n;
  *plo = lo + (long long)(W.bs_win_k * step);
  *phi = lo + (long long)((W.bs_win_k + 1) * step);
}

static int bs_window_excluded (void)
{
  long long plo, phi;
  bs_window (&plo, &phi);
  return bs_excluded (plo, phi);
}

static void bs_tune_window (dsd_opts * opts, dsd_state * state)
{
  bs_window (&W.bs_plo, &W.bs_phi);
  W.bs_win = (W.bs_plo + W.bs_phi) / 2;
  //the RTL captures [tuned - rate/4, tuned + 3 rate/4] and the spectrum shows the top quarter of
  //that wrapped onto its left edge, so the window goes in the clean -15%..+45% stretch. The tuned
  //spot carries a small DC tone from the IQ conversion: keep it halfway between 6.25 kHz channels
  long long t = W.bs_plo + (long long)(0.15 * W.bs_rate) - 4000;
  W.bs_tuned = llround ((t - 3125) / 6250.0) * 6250 + 3125;
  do_tune (opts, state, (long)W.bs_tuned);
  W.bs_t = spectrum_now ();
  W.bs_frames = 0;
  W.bs_npeaks = W.bs_peak_idx = 0;
  W.bs_state = BS_TUNE;
}

//step to the next window, through the ranges in order; wrapping around starts a new pass
static void bs_step_window (void)
{
  W.bs_win_idx++;
  if (++W.bs_win_k >= W.bs_win_n)
  {
    W.bs_win_k = 0;
    if (++W.bs_range >= W.bs_nranges)
    {
      W.bs_range = 0;
      W.bs_win_idx = 0;
      W.bs_pass++;
    }
    W.bs_win_n = bs_windows (W.bs_range);
  }
}

//windows wholly inside an exclusion aren't worth a retune (all of them excluded: tune the next one anyway)
static void bs_next_window (dsd_opts * opts, dsd_state * state)
{
  bs_step_window ();
  for (int i = 0; i < W.bs_win_total && bs_window_excluded (); i++) bs_step_window ();
  bs_tune_window (opts, state);
}

//tune a queued carrier and listen there for every protocol's sync, the decoder waiting on AUTO
//(which takes P25p1, DMR, YSF, D-STAR and X2-TDMA itself)
static void bs_probe (dsd_opts * opts, dsd_state * state)
{
  bs_peak * pk = &W.bs_peaks[W.bs_peak_idx];
  do_tune (opts, state, (long)pk->freq);
  web_detect_reset (); //also for a carrier within 3 kHz of the window's tuned spot, which do_tune leaves alone
  bs_forget_ids (state);
  //NXDN/dPMR/M17 only look for sync above the RMS squelch, and so does the sync detector: just over
  //the noise lets weak carriers through but keeps noise from feeding their short sync words
  opts->rtl_squelch_level = (int)(W.bs_noise * 1.6f) + 1;
  apply_mode (opts, state, "auto");
  W.bs_t = spectrum_now ();
  W.bs_find = -1;
  W.bs_reject = 0;
  W.bs_quiet = 0;
  W.bs_quiet_t = W.bs_t;
  W.bs_hold.since = 0;
  W.bs_gone_since = 0;
  W.bs_desc[0] = 0;
  W.bs_analog = 0;
  W.bs_near_n = 0;
  W.bs_state = BS_PROBE;
}

static void bs_next_peak (dsd_opts * opts, dsd_state * state)
{
  if (++W.bs_peak_idx < W.bs_npeaks) bs_probe (opts, state);
  else bs_next_window (opts, state);
}

static void bs_fail (const char * msg)
{
  snprintf (W.bs_msg, sizeof(W.bs_msg), "%s", msg);
  web_log ("Band scan %s", msg);
}

static void bs_stop (dsd_opts * opts, dsd_state * state, const char * why)
{
  if (W.bs_state == BS_OFF) return;
  int parked = W.bs_state == BS_FOUND || W.bs_state == BS_FIXED;
  if (W.bs_state == BS_FOUND) bs_save (opts, state); //it decoded: keep the find
  W.bs_state = BS_OFF;
  spectrum_configure (0, W.bs_saved_fps, W.bs_saved_avg);
  opts->rtl_squelch_level = W.bs_saved_sql;
  //stopped mid sweep: back to the decoder from before the scan (a find keeps the one that decodes it)
  if (!parked && W.bs_saved_mode[0] && strcmp (mode_key (opts, state), W.bs_saved_mode) != 0)
    apply_mode (opts, state, W.bs_saved_mode);
  update_analog (opts, state);
  web_log ("Band scan stopped%s.", why);
}

//the bookmark scan stops where it is: the receiver stays on that bookmark, with its decoder
static void sc_stop (const char * why)
{
  if (W.sc_state == SC_OFF) return;
  W.sc_state = SC_OFF;
  W.sc_held = 0;
  web_log ("Bookmark scan stopped%s.", why);
}

//----------------------------------------------------------------------------
// Trunking from the browser: one click on a control channel, stop, skip a call
//----------------------------------------------------------------------------

static void trunk_start (dsd_opts * opts, dsd_state * state)
{
  if (opts->audio_in_type != 3 && opts->use_rigctl != 1)
  {
    web_log ("Trunking needs a receiver DSD-FME can retune: the RTL-SDR input (-i rtl) or rigctl (-U).");
    return;
  }
  bs_stop (opts, state, " (trunking enabled)");
  sc_stop (" (trunking enabled)");
  peak_cancel ();
  long long cc[6];
  int ncc = web_p25_cc_list (cc, 6);
  int st = state->lastsynctype;
  if (ncc > 0 || st == 0 || st == 1 || st == 35 || st == 36)
  {
    //Phase 2 voice needs the TDMA decoder; a Phase 1 system decodes cleaner with P25p1 alone
    int tdma = st == 35 || st == 36;
    for (int i = 0; i < 16; i++) if (state->p25_base_freq[i] && state->p25_chan_tdma[i]) tdma = 1;
    const char * cur = mode_key (opts, state);
    const char * want = tdma ? "tdma" : (!strcmp (cur, "tdma") ? "tdma" : "p25p1");
    if (strcmp (cur, want))
    {
      apply_mode (opts, state, want);
      web_log ("Decoder: %s (for trunking)", opts->output_name);
    }
    //where to look when the control channel goes: this site's control channel, then its secondary ones
    if (ncc > 0)
    {
      memset (state->trunk_lcn_freq, 0, sizeof(state->trunk_lcn_freq));
      for (int i = 0; i < ncc; i++) state->trunk_lcn_freq[i] = (long int)cc[i];
      state->lcn_freq_count = ncc;
      state->lcn_freq_roll = 0;
      state->p25_cc_freq = (long int)cc[0]; //as this site announces it (a stale one would pull the hunt elsewhere)
    }
    //started on another channel of the site (a voice or data channel that announces the system)
    if (state->p25_cc_freq && opts->audio_in_type == 3 && current_freq (opts) != state->p25_cc_freq)
    {
      do_tune (opts, state, state->p25_cc_freq);
      web_log ("Tuned to the control channel, %.6f MHz", state->p25_cc_freq / 1e6);
    }
  }
  opts->scanner_mode = 0;
  opts->p25_trunk = 1;
  state->last_cc_sync_time = time (NULL); //no control channel hunt before it had a chance
  update_analog (opts, state); //no analog fallback while trunking
  web_log ("Trunking on: following calls from the control channel.");
}

//back: return to the control channel first, so the receiver stays on the system
static void trunk_stop (dsd_opts * opts, dsd_state * state, int back, const char * why)
{
  if (!opts->p25_trunk) return;
  if (back && opts->p25_is_tuned && state->p25_cc_freq) return_to_cc (opts, state);
  opts->p25_trunk = 0;
  update_analog (opts, state);
  web_log ("Trunking off%s.", why);
}

static double jv_val (jv * e)
{
  if (!e) return 0;
  if (e->t == JV_NUM) return e->num;
  if (e->t == JV_STR && e->str) return strtod (e->str, NULL);
  return 0;
}

//exclusions from the web: [lo, hi] pairs in Hz, a single frequency comes as [f, f]
static void bs_set_excl (jv * arr)
{
  W.bs_nex = 0;
  for (jv * r = jv_first (arr); r && W.bs_nex < BS_MAX_EXCL; r = r->next)
  {
    long long a = llround (jv_val (jv_at (r, 0))), b = llround (jv_val (jv_at (r, 1)));
    if (a <= 0 || b <= 0) continue;
    if (b < a) { long long t = a; a = b; b = t; }
    W.bs_ex_lo[W.bs_nex] = a - BS_EXCL_TOL;
    W.bs_ex_hi[W.bs_nex] = b + BS_EXCL_TOL;
    W.bs_nex++;
  }
}

static void bs_start (dsd_opts * opts, dsd_state * state, jv * cmd)
{
  W.bs_msg[0] = 0;
  if (W.bs_state != BS_OFF) return;
  peak_cancel ();
#ifdef USE_RTLSDR
  if (opts->audio_in_type != 3)
  {
    bs_fail ("needs the RTL-SDR input (-i rtl) to sweep and to see the spectrum.");
    return;
  }
  long long lo[BS_MAX_RANGES], hi[BS_MAX_RANGES];
  int n = 0;
  jv * arr = jv_get (cmd, "ranges");
  for (jv * r = jv_first (arr); r && n < BS_MAX_RANGES; r = r->next)
  {
    long long a = llround (jv_val (jv_at (r, 0))), b = llround (jv_val (jv_at (r, 1)));
    if (a < RTL_FMIN) a = RTL_FMIN;
    if (b > RTL_FMAX) b = RTL_FMAX;
    if (b - a < 10000) continue;
    lo[n] = a; hi[n] = b; n++;
  }
  if (!n) { bs_fail ("needs a frequency range between 24 and 1800 MHz."); return; }

  //the same bands as last time pick up where that run stopped
  int same = n == W.bs_nranges && W.bs_pass > 0;
  for (int i = 0; same && i < n; i++) same = lo[i] == W.bs_lo[i] && hi[i] == W.bs_hi[i];

  float thr = (float)jv_num (cmd, "threshold", 10);
  W.bs_thr_db = thr < 4 ? 4 : (thr > 40 ? 40 : thr);
  W.bs_skip_known = jv_bool (cmd, "skip_known", 1);
  W.bs_keep_going = jv_bool (cmd, "keep_going", 0);
  bs_set_excl (jv_get (cmd, "exclude"));

  //the scan owns the tuner and the decoder choice
  sc_stop (" (band scan started)");
  if (opts->p25_trunk || opts->scanner_mode || W.auto_decode || W.auto_tune)
    web_log ("Band scan: trunking, scanner, auto-decode and auto-tune switched off.");
  opts->p25_trunk = 0; opts->scanner_mode = 0;
  W.auto_decode = 0; W.auto_tune = 0;

  snprintf (W.bs_saved_mode, sizeof(W.bs_saved_mode), "%s", mode_key (opts, state));
  int fft, fps, avg;
  spectrum_get_config (&fft, &fps, &avg);
  W.bs_saved_fps = fps;
  W.bs_saved_avg = avg;
  spectrum_configure (0, 30, 8);          //faster and steadier spectra, shorter windows
  W.bs_saved_sql = opts->rtl_squelch_level; //probes set their own from the measured noise
  W.bs_noise = 0;

  //a window is the clean 60% of the capture span (see bs_tune_window), less room for the tuning raster
  W.sf.power = W.sf_power;
  uint32_t rate = spectrum_copy_latest (&W.sf, 16384) ? W.sf.rate : 1008000;
  W.bs_rate = rate;
  W.bs_span = (long long)(rate * 0.6) - 8000;

  if (!same)
  {
    memcpy (W.bs_lo, lo, sizeof(long long) * n);
    memcpy (W.bs_hi, hi, sizeof(long long) * n);
    W.bs_nranges = n;
    W.bs_range = W.bs_win_k = W.bs_win_idx = 0;
    W.bs_pass = 1;
    W.bs_nskip = 0;
    W.bs_found = 0;
    W.bs_nan = 0;
  }
  W.bs_win_total = 0;
  for (int i = 0; i < W.bs_nranges; i++) W.bs_win_total += bs_windows (i);
  W.bs_win_n = bs_windows (W.bs_range);
  if (W.bs_win_k >= W.bs_win_n) W.bs_win_k = 0;
  if (bs_window_excluded ()) bs_next_window (opts, state);
  else bs_tune_window (opts, state);
  update_analog (opts, state); //no analog passthrough while scanning
  web_log ("Band scan %s: %d range%s, %d windows per pass, threshold %.0f dB, %d exclusion%s.", same ? "resumed" : "started",
           W.bs_nranges, W.bs_nranges == 1 ? "" : "s", W.bs_win_total, W.bs_thr_db, W.bs_nex, W.bs_nex == 1 ? "" : "s");
#else
  UNUSED2 (opts, state);
  UNUSED (cmd);
  bs_fail ("needs DSD-FME built with RTL-SDR support.");
#endif
}

static void run_band_scan (dsd_opts * opts, dsd_state * state)
{
  if (W.bs_state == BS_OFF || W.bs_state == BS_FIXED) return;
  double now = spectrum_now ();

  if (W.bs_state == BS_TUNE)
  {
    //sum a few spectra taken after the retune settled, then queue the carriers in the window
    if (now - W.bs_t < BS_SETTLE) return;
    W.sf.power = W.sf_power;
    if (!spectrum_copy_latest (&W.sf, 16384) || W.sf.seq == W.bs_seq || W.sf.start_time < W.bs_t + BS_SETTLE
        || (long long)W.sf.center != W.bs_tuned)
    {
      if (now - W.bs_t > 5.0) bs_next_window (opts, state); //no spectrum for this window, move on
      return;
    }
    W.bs_seq = W.sf.seq;
    if (W.bs_frames == 0 || W.bs_nbins != W.sf.bins)
    {
      memset (W.bs_acc, 0, sizeof(W.bs_acc));
      W.bs_nbins = W.sf.bins;
      W.bs_frames = 0;
    }
    for (int i = 0; i < W.sf.bins; i++) W.bs_acc[i] += W.sf.power[i];
    if (++W.bs_frames < 3) return;

    //the tuned spot sits between channels, so the channel level there is a noise reference
    //(lowest seen, drifting up slowly in case one window had a carrier next door)
    float rms = (float)opts->rtl_rms;
    if (W.bs_noise <= 0 || rms < W.bs_noise) W.bs_noise = rms;
    else W.bs_noise += 0.1f * (rms - W.bs_noise);

    bs_peak found[BS_MAX_PEAKS];
    int n = bs_find_peaks (W.bs_acc, W.bs_nbins, W.bs_tuned, W.sf.rate, W.bs_plo, W.bs_phi,
                           W.bs_thr_db, 0, found, BS_MAX_PEAKS);
    W.bs_npeaks = 0;
    for (int i = 0; i < n; i++)
    {
      if (W.bs_skip_known && bm_near (found[i].freq, 3000)) continue;
      if (bs_skipped (found[i].freq, now)) continue;
      if (bs_excluded (found[i].freq, found[i].freq)) continue;
      W.bs_peaks[W.bs_npeaks++] = found[i];
    }
    W.bs_peak_idx = 0;
    if (W.bs_npeaks) bs_probe (opts, state);
    else bs_next_window (opts, state);
    return;
  }

  if (W.bs_state == BS_PROBE)
  {
    bs_peak * pk = &W.bs_peaks[W.bs_peak_idx];
    float snr = bs_center_snr ();
    if (snr > -900)
    {
      if (snr < W.bs_thr_db - 4.0f) { if (W.bs_gone_since == 0) W.bs_gone_since = now; }
      else W.bs_gone_since = 0;
    }
    //a CTCSS tone or DCS code: analog FM, no decoder needed (untoned carriers go through them all)
    web_analog_info an;
    web_analog_get (&an);
    //is the tone this carrier's? The RTL channel filter lets strong carriers in from anywhere in the
    //capture (13-34 dB down), and strong ones make intermodulation products that show up as weak
    //carriers. So not when a find of this scan with the same tone stands 10 dB over it right now,
    //nor with any carrier 12 dB over it within 40 kHz (in the sweep or while probing: carriers key
    //up and down)
    if (snr > -900 && W.sf.seq != W.bs_near_seq)
    {
      W.bs_near_seq = W.sf.seq;
      float nd = snr >= W.bs_thr_db - 4.0f ? bs_neighbor_db () : -999;
      if (nd > -900) W.bs_near[W.bs_near_n++ % 8] = nd;
      else W.bs_near_n = 0; //the carrier is off: what was near it then says nothing about its tone
    }
    int leak = 0;
    if (an.tone[0])
    {
      //the median of the last spectra: one taken while the carrier keys up (or the dongle settles)
      //says nothing
      int m = W.bs_near_n < 8 ? W.bs_near_n : 8;
      float v[8];
      memcpy (v, W.bs_near, sizeof(v));
      for (int i = 1; i < m; i++)
        for (int j = i; j > 0 && v[j] < v[j-1]; j--) { float t = v[j]; v[j] = v[j-1]; v[j-1] = t; }
      if (m >= 3 && v[m / 2] >= 12.0f) leak = 1;
      for (int j = 0; j < W.bs_npeaks && !leak; j++)
        if (j != W.bs_peak_idx && llabs (W.bs_peaks[j].freq - pk->freq) <= 40000 && W.bs_peaks[j].snr >= pk->snr + 12.0f) leak = 1;
      for (int j = 0; j < W.bs_nan && !leak; j++)
        if (llabs (W.bs_an[j].freq - pk->freq) > 3000 && !strcmp (W.bs_an[j].tone, an.tone) && bs_level_at (W.bs_an[j].freq, (long long)W.sf.center) >= 10.0f)
          leak = 2;
    }
    if (leak)
    {
      //no decoder would hear anything but that carrier either; not on the skip list, so a later
      //pass (with that one quiet) looks again
      web_log ("Band scan: %s heard on %.6f MHz, but %s may be what is heard; looking again later.", an.tone, pk->freq / 1e6,
               leak == 2 ? "a stronger carrier with the same tone" : "a carrier 12 dB stronger within 40 kHz");
      bs_next_peak (opts, state);
      return;
    }
    if (an.tone[0])
    {
      W.bs_analog = 1;
      W.bs_lock_sync = -1;
      snprintf (W.bs_tone, sizeof(W.bs_tone), "%s", an.tone);
      snprintf (W.bs_desc, sizeof(W.bs_desc), "Analog FM %s", an.tone);
      apply_mode (opts, state, "analog"); //what plays when the scan holds here
      W.bs_t = now;
      W.bs_state = BS_FOUND;
      return;
    }
    if (state->carrier == 1)
    {
      //short sync words false trigger on noise and analog audio, only a sync that holds counts
      if (W.bs_hold.since == 0) hold_start (&W.bs_hold, now);
      if (hold_ok (opts, &W.bs_hold, now))
      {
        W.bs_lock_sync = state->lastsynctype;
        bs_describe (opts, state);
        W.bs_t = now;
        W.bs_state = BS_FOUND;
        return;
      }
      if (!hold_stale (&W.bs_hold, now)) return; //give it its windows; a false chain doesn't stop the listening
    }
    else W.bs_hold.since = 0;
    if (W.bs_gone_since && now - W.bs_gone_since > 1.0)
    {
      bs_next_peak (opts, state); //the transmission ended, it gets another look on a later pass
      return;
    }
    //the sync detector: a protocol it hears gets its decoder (AUTO may take it as it is), whose
    //sync then has 4 s of signal to hold, or else the next protocol heard gets its turn; with
    //nothing (more) heard in 3 s of signal the carrier is left alone (the tone detectors are done
    //by then too). The clock limits are for a carrier that keeps the squelch shut (no listening
    //time) and a decoder holding false syncs (the decoder reads that audio as frames)
    web_detect_info d;
    web_detect_get (&d);
    if (W.bs_find >= 0)
    {
      if (d.listen - W.bs_find_listen < 4.0 && now - W.bs_find_t < 8.0) return;
      web_log ("Band scan: %s heard on %.6f MHz, but its sync didn't hold.", web_detect_name (W.bs_find), pk->freq / 1e6);
      W.bs_reject |= 1u << W.bs_find;
      W.bs_find = -1;
      W.bs_quiet = d.listen;
      W.bs_quiet_t = now;
      if (!mode_is_auto (opts)) apply_mode (opts, state, "auto");
      return;
    }
    if (d.fam >= 0 && !(W.bs_reject >> d.fam & 1))
    {
      if (follow_find (opts, state, &d, "Band scan") < 0) { W.bs_reject |= 1u << d.fam; return; }
      W.bs_find = d.fam;
      W.bs_find_listen = d.listen;
      W.bs_find_t = now;
      return;
    }
    if (d.listen - W.bs_quiet < 3.0 && now - W.bs_quiet_t < 8.0) return;
    bs_skip_add (pk->freq, now); //live carrier no decoder locks on: analog, paging, unsupported digital
    bs_next_peak (opts, state);
    return;
  }

  if (W.bs_state == BS_FOUND)
  {
    //a few seconds of decoding pick up ids (color code, NAC, RAN, callsign) for the name
    if (state->carrier == 1 && !W.bs_analog) bs_describe (opts, state);
    if (now - W.bs_t < 3.0 && state->carrier == 1 && !W.bs_analog) return;
    bs_save (opts, state);
    if (W.bs_keep_going) bs_next_peak (opts, state);
    else
    {
      W.bs_state = BS_FIXED;
      web_log ("Band scan: holding on %.6f MHz, Continue keeps looking.", W.bs_last_freq / 1e6);
    }
  }
}

//----------------------------------------------------------------------------
// Bookmark scan: step through the bookmarks selected in the list, in frequency
// order, each with its own decoder, and stop on the active ones. Active is
// what the decoder plays: a digital sync, or, for a decoder that plays analog
// FM (Analog, AUTO or auto-decode with Analog on, Monitor), the channel open
// over the squelch (with SDR++, its audio not silent). An open channel gives
// any other decoder the hang time (at least SC_SYNC) to find its sync. The
// scan moves on Hang seconds after the bookmark goes quiet; leaving one that
// is still on (Skip, a signal its decoder doesn't take) passes it over until
// it is found quiet. With the RTL spectrum, the selected
// bookmarks in the clean part of the capture are judged on it without a
// retune: the quiet ones are passed over, and when all of them are quiet the
// receiver stays where it is.
//----------------------------------------------------------------------------

static int sc_skipped (int id)
{
  for (int i = 0; i < W.sc_nskip; i++)
    if (W.sc_skip[i] == id) return 1;
  return 0;
}

static void sc_skip_set (int id, int on)
{
  for (int i = 0; i < W.sc_nskip; i++)
    if (W.sc_skip[i] == id)
    {
      if (!on) W.sc_skip[i] = W.sc_skip[--W.sc_nskip];
      return;
    }
  if (on && W.sc_nskip < SC_MAX_SKIP) W.sc_skip[W.sc_nskip++] = id;
}

//tune a bookmark with its decoder (one that keeps the current decoder gets the one from before the
//scan), without tune_bookmark's logs: the scan does this every second or so
static void sc_tune (dsd_opts * opts, dsd_state * state, const web_bookmark * bm)
{
  //the channel left behind is still on (synced, or listened to and still over the squelch): the decoder
  //may sync on its samples still coming, and such a carrier only drops after 1800 symbols without a sync
  web_analog_info an;
  web_analog_get (&an);
  int stale = state->carrier == 1 || (an.active && W.sc_state == SC_LISTEN);
  const char * m = bm->mode[0] ? bm->mode : W.sc_mode0;
  const char * mod = bm->mod[0] ? bm->mod : (bm->mode[0] ? "" : W.sc_mod0);
  W.auto_decode = !strcmp (m, "autodecode");
  if (!W.auto_decode && m[0]) apply_mode (opts, state, m);
  do_tune (opts, state, (long)bm->freq);
  noCarrier (opts, state);
  web_act_retuned ();
  if (W.auto_decode) ad_restart (opts, state, 1);
  if (mod[0]) set_modulation (opts, state, mod);
  double now = spectrum_now (), settle = web_retune_settle (opts);
  //the spectrum shows the new channel sooner than the decoder hears it: two transfers after the retune
  //its frames hold none of the old one's samples (the band scan's BS_SETTLE at the default rate)
  W.sc_view_t = now + (settle - 0.25 > BS_SETTLE ? settle - 0.25 : BS_SETTLE);
  if (stale) settle += 1800.0 * (state->samplesPerSymbol > 0 ? state->samplesPerSymbol : 10) / 48000.0;
  W.sc_bm = *bm;
  W.sc_ready = W.sc_check = now + settle;
  W.sc_rest = 0;
  W.sc_state = SC_HOP;
}

//the noise floor (median bin) of the newest spectrum when it shows the current tuning settled, 0 when
//there is none (RTL input only)
static float sc_view (dsd_opts * opts)
{
  static float tmp[16384], nf;
  static uint64_t seq;
  if (opts->audio_in_type != 3) return 0;
  W.sf.power = W.sf_power;
  if (!spectrum_copy_latest (&W.sf, 16384) || W.sf.bins < 64 || W.sf.rate == 0) return 0;
  if ((long long)W.sf.center != (long long)current_freq (opts) || W.sf.start_time < W.sc_view_t) return 0;
  if (W.sf.seq != seq)
  {
    seq = W.sf.seq;
    memcpy (tmp, W.sf.power, sizeof(float) * W.sf.bins);
    nf = select_kth (tmp, W.sf.bins, W.sf.bins / 2);
  }
  return nf > 0 ? nf : 0;
}

//dB the 6 kHz around freq stand over the noise floor nf in that spectrum, without the IQ conversion's
//DC tone at the tuned frequency (on its own it lifts 6 kHz of weak noise by 7 dB); -999 outside the
//clean part of the capture (-15 %..+45 % of the span around the tuned frequency, as the band scan's
//peak finder)
static float sc_view_level (long long freq, float nf)
{
  int n = W.sf.bins;
  double hz = (double)W.sf.rate / n, off = (double)(freq - (long long)W.sf.center);
  if (off < -0.15 * W.sf.rate || off > 0.45 * W.sf.rate) return -999;
  int m = n / 2 + (int)llround (off / hz), h = (int)(3000.0 / hz);
  if (h < 1) h = 1;
  if (m - h < 0 || m + h >= n) return -999;
  double s = 0;
  for (int i = m - h; i <= m + h; i++)
  {
    double p = W.sf.power[i] - spectrum_dc_power (i - n / 2);
    if (p > 0) s += p;
  }
  return s > 0 ? 10.0f * log10f ((float)(s / ((2 * h + 1) * (double)nf))) : -999;
}

//Auto floor is still setting the squelch for this tuning (from its first settled spectrum, and the audio
//needs a moment to be measured against it): a bookmark isn't found quiet under the last one's floor. Up
//to 1 s after the retune, so a missing spectrum doesn't hold the scan
static int sq_pending (dsd_opts * opts, double now)
{
  if (!W.sq_auto || opts->audio_in_type != 3 || now - W.sq_reset_t >= 1.0) return 0;
  return W.sq_new || now - W.sq_floor_t < 0.1;
}

//dB a signal has to stand over the noise floor on the spectrum: the squelch margin, at least 3
static float sc_thr (void)
{
  return W.sq_margin > 3 ? (float)W.sq_margin : 3.0f;
}

//the tuned bookmark's channel is open: over the squelch and, with the RTL, on the spectrum too, since
//the RMS squelch also opens on strong carriers elsewhere in the capture (the demod's filter takes them
//in 13-34 dB down). 1 open, 0 not, -1 not known yet (over the squelch, no settled spectrum yet)
static int sc_open (dsd_opts * opts, const web_analog_info * an)
{
  if (!an->active) return 0;
  if (opts->audio_in_type != 3) return 1; //after the receiver's own squelch (SDR++)
  float nf = sc_view (opts);
  if (nf <= 0) return -1;
  float lv = sc_view_level (W.sc_bm.freq, nf);
  return lv <= -900 || lv >= sc_thr ();
}

//on to the next selected bookmark. With a settled RTL spectrum, the ones in its clean part that show no
//carrier are passed over without a retune; when that is all of them, the receiver stays where it is
static void sc_next (dsd_opts * opts, dsd_state * state)
{
  int n = bm_scan_count (0, 0, NULL);
  if (n == 0) { sc_stop (": no bookmark is selected any more"); return; }
  float nf = sc_view (opts), thr = sc_thr ();
  web_bookmark bm = W.sc_bm, first = W.sc_bm;
  int seen = 0, quiet = 0, have_first = 0;
  for (int k = 0; k < n && bm_scan_next (bm.freq, bm.id, &bm); k++)
  {
    if (bm.id == W.sc_bm.id && bm.freq == W.sc_bm.freq) break; //round the list, back to the one tuned
    if (!have_first) { first = bm; have_first = 1; }
    float lv = nf > 0 ? sc_view_level (bm.freq, nf) : -999;
    if (lv > -900 && (lv < thr || sc_skipped (bm.id)))
    {
      if (lv < thr) { sc_skip_set (bm.id, 0); quiet++; } //quiet: no longer passed over
      seen++;
      continue;
    }
    W.sc_inview = quiet;
    sc_tune (opts, state, &bm);
    return;
  }
  W.sc_inview = quiet;
  //nothing else to tune: stay and look again after a dwell, unless the one tuned was put out (or moved)
  //meanwhile
  int pos = 0;
  bm_scan_count (W.sc_bm.freq, W.sc_bm.id, &pos);
  if (!pos && have_first) { sc_tune (opts, state, &first); return; }
  W.sc_rest = seen > 0;
  W.sc_check = spectrum_now ();
  W.sc_state = SC_HOP;
}

static void sc_fail (const char * msg)
{
  snprintf (W.sc_msg, sizeof(W.sc_msg), "%s", msg);
  web_log ("Bookmark scan %s", msg);
}

//Hang, also while it runs
static void sc_opts (jv * cmd)
{
  if (jv_has (cmd, "hang"))
  {
    float h = (float)jv_num (cmd, "hang", 2);
    W.sc_hang = !(h >= 0) ? 0 : (h > 600 ? 600 : h);
  }
}

static void sc_start (dsd_opts * opts, dsd_state * state, jv * cmd)
{
  sc_opts (cmd);
  if (W.sc_state != SC_OFF) return;
  W.sc_msg[0] = 0;
  peak_cancel ();
  if (opts->audio_in_type != 3 && opts->use_rigctl != 1)
  {
    sc_fail ("needs a receiver DSD-FME can retune: the RTL-SDR input (-i rtl) or rigctl (-U).");
    return;
  }
  web_bookmark bm;
  if (!bm_scan_next (current_freq (opts) - 1, 0x7FFFFFFF, &bm)) //from the tuned frequency up
  {
    sc_fail ("has nothing to scan: select the bookmarks to scan.");
    return;
  }
  //the scan owns the tuner, and each bookmark brings its decoder
  bs_stop (opts, state, " (bookmark scan started)");
  trunk_stop (opts, state, 0, " (bookmark scan started)");
  if (opts->scanner_mode || W.auto_tune) web_log ("Bookmark scan: scanner and auto-tune switched off.");
  opts->scanner_mode = 0;
  W.auto_tune = 0;
  snprintf (W.sc_mode0, sizeof(W.sc_mode0), "%s", W.auto_decode ? "autodecode" : mode_key (opts, state));
  snprintf (W.sc_mod0, sizeof(W.sc_mod0), "%s", opts->mod_qpsk ? "qpsk" : (opts->mod_gfsk ? "gfsk" : "c4fm"));
  W.sc_nskip = 0;
  W.sc_held = 0;
  W.sc_inview = 0;
  sc_tune (opts, state, &bm);
  int n = bm_scan_count (0, 0, NULL);
  web_log ("Bookmark scan started: %d bookmark%s, %.1f s hang.", n, n == 1 ? "" : "s", W.sc_hang);
}

static void run_bm_scan (dsd_opts * opts, dsd_state * state)
{
  if (W.sc_state == SC_OFF) return;
  double now = spectrum_now ();
  if (now < W.sc_ready) return; //the old channel's audio and samples are still coming
  web_analog_info an;
  web_analog_get (&an);
  int sync = state->carrier == 1, plays = analog_wanted (opts), id = W.sc_bm.id, open = sc_open (opts, &an);
  if (open < 0)
  {
    //over the squelch, but the spectrum doesn't show this tuning yet (it runs a transfer behind): wait
    //for it a while before taking the squelch's word
    if (W.sc_state == SC_HOP && !sync && now - W.sc_ready < 1.5) return;
    open = 1;
  }

  if (W.sc_state == SC_HOP)
  {
    if (!sync && !open)
    {
      sc_skip_set (id, 0); //found quiet: no longer passed over
      if (!W.sc_held && now - W.sc_check >= SC_DWELL && !sq_pending (opts, now)) sc_next (opts, state);
      return;
    }
    if (sc_skipped (id) && !W.sc_held)
    {
      if (now - W.sc_check >= SC_DWELL) sc_next (opts, state); //still on: passed over
      return;
    }
    W.sc_state = SC_LISTEN;
    W.sc_open = W.sc_last = now;
    W.sc_synced = sync;
    W.sc_rest = 0;
    web_log ("Bookmark scan: %s, %.6f MHz, active.", W.sc_bm.name, W.sc_bm.freq / 1e6);
    return;
  }

  //SC_LISTEN: what its decoder plays keeps it here, a digital sync or (a decoder that plays analog FM)
  //the open channel
  if (sync) W.sc_synced = 1;
  if (sync || (open && plays)) W.sc_last = now;
  if (W.sc_held) return;
  double wait = W.sc_hang;
  if (!plays && !W.sc_synced && wait < SC_SYNC) wait = SC_SYNC; //time for its decoder to find the sync
  if (now - W.sc_last < wait) return;
  if (sync || open) sc_skip_set (id, 1); //left while still on: passed over until found quiet
  sc_next (opts, state);
}

//----------------------------------------------------------------------------
// Squelch: Auto floor holds the RMS squelch a margin over the noise floor
//
// The spectrum and the channel RMS are fed the same IQ, so the noise floor of
// the spectrum (a low percentile over the clean part of the capture, where
// most bins are noise) converts into the RMS a channel with only noise on it
// shows: through the window's noise bandwidth and the demod's decimation
// filter (rtl_dev_noise_gain). It follows gain and AGC changes and holds on a
// channel that never goes quiet; a retune gets a floor from its first settled
// spectrum, which the bookmark scan waits for on each hop. Channel floor takes
// the tuned frequency's own quiet level instead, once. The band scan sets a squelch for each carrier it
// probes and puts this one back when it stops; Auto floor waits for it.
//----------------------------------------------------------------------------

#define SQ_MARGIN 4    //dB over the floor by default: opens about 2 dB over the noise in the channel

static int sq_level (float rms)
{
  return (int)(rms * powf (10.0f, W.sq_margin / 20.0f)) + 1;
}

static void sq_set (dsd_opts * opts, int level)
{
  opts->rtl_squelch_level = level;
  W.sq_mine = level;
}

//a retune or an RF setting change: the floor and the channel level are measured again
static void sq_restart (void)
{
  W.sq_reset_t = spectrum_now ();
  W.sq_frames = 0;
  W.sq_chan = 0;
  W.sq_new = 1;
}

#ifdef USE_RTLSDR
//floor of the summed spectra, and the RMS a channel with only that noise on it shows
static void sq_floor (double bin_unit)
{
  static float tmp[16384];
  int n = W.sq_bins, m = 0;
  //-15%..+45% of the span around the tuned frequency: the left quarter is the top of the
  //capture wrapped around, and the capture edges roll off (as in bs_find_peaks)
  for (int i = n / 2 - (int)(0.15 * n); i < n / 2 + (int)(0.45 * n); i++) tmp[m++] = W.sq_acc[i];
  double p = select_kth (tmp, m, (int)(0.3 * m)) / W.sq_frames;
  //a noise bin is chi-square with 2 degrees of freedom per FFT summed into it, so its 30th
  //percentile sits under the mean (Wilson-Hilferty, z = -0.524)
  double v = 2.0 / (9.0 * 2.0 * W.sq_ffts), q = 1.0 - v - 0.524 * sqrt (v);
  double fl = p / (q * q * q);
  W.sq_frames = 0;
  if (!(fl > 0) || !(bin_unit > 0)) return;
  W.sq_new = 0;
  W.sq_floor_t = spectrum_now ();
  W.sq_floor_db = (float)(10.0 * log10 (fl));
  W.sq_floor = (float)sqrt (rtl_dev_noise_gain () * fl / (2.0 * bin_unit)); //per I or Q, as rms() reads it
}
#endif

static void run_squelch (dsd_opts * opts)
{
#ifdef USE_RTLSDR
  if (opts->audio_in_type != 3) return;
  double now = spectrum_now ();
  //a retune restarts the measurements at once, so the settle time counts from the retune itself
  long f = current_freq (opts);
  if (f != W.sq_freq)
  {
    W.sq_freq = f;
    sq_restart ();
  }
  if (now - W.sq_t < 0.1) return;
  W.sq_t = now;

  //the tuned frequency's quiet level: the lowest RMS since the retune, creeping up (~10 s) so one
  //dip doesn't hold it down for good; right after a retune the RTL hands over muted samples
  float r = (float)opts->rtl_rms;
  if (now - W.sq_reset_t > 0.5 && r > 0)
  {
    if (W.sq_chan <= 0 || r < W.sq_chan) W.sq_chan = r;
    else W.sq_chan += 0.01f * (r - W.sq_chan);
  }

  //about a second of spectra from the settled receiver, then the floor
  spectrum_frame * sf = &W.sq_sf;
  sf->power = W.sq_power;
  if (spectrum_copy_latest (sf, 16384) && sf->seq != W.sq_seq && sf->start_time > W.sq_reset_t + BS_SETTLE)
  {
    W.sq_seq = sf->seq;
    if (W.sq_frames && (sf->bins != W.sq_bins || sf->center != W.sq_center || sf->rate != W.sq_rate)) W.sq_frames = 0;
    if (W.sq_frames == 0)
    {
      memset (W.sq_acc, 0, sizeof(float) * sf->bins);
      W.sq_bins = sf->bins;
      W.sq_center = sf->center;
      W.sq_rate = sf->rate;
      W.sq_t0 = sf->data_time;
      W.sq_ffts = 0;
    }
    for (int i = 0; i < sf->bins; i++) W.sq_acc[i] += sf->power[i];
    W.sq_frames++;
    W.sq_ffts += sf->avg;
    //the percentile over thousands of bins is steady within one frame, so the first floor after a
    //retune or an RF change comes from its first settled frame, about 0.6 s after it (the bookmark
    //scan's hops wait for it, sq_pending), and soon at startup, whose squelch may sit under the noise.
    //Later ones cover a second
    if (W.sq_new || W.sq_floor <= 0 || (W.sq_frames >= 4 && sf->data_time - W.sq_t0 >= 1.0)) sq_floor (sf->bin_unit);
  }

  if (W.bs_state != BS_OFF)
  {
    W.sq_scan = 1;
    return;
  }
  if (W.sq_scan) //the scan's restore isn't a change from elsewhere
  {
    W.sq_scan = 0;
    W.sq_mine = opts->rtl_squelch_level;
  }
  if (opts->rtl_squelch_level != W.sq_mine) //set elsewhere (the ncurses menu): that level stays
  {
    if (W.sq_auto) web_log ("Squelch set to %d outside the web page, Auto floor off.", opts->rtl_squelch_level);
    W.sq_auto = 0;
    W.sq_mine = opts->rtl_squelch_level;
  }
  if (W.sq_auto && W.sq_floor > 0)
  {
    int want = sq_level (W.sq_floor), cur = opts->rtl_squelch_level;
    if (abs (want - cur) * 100 > abs (cur) * 3) sq_set (opts, want); //moves of over 3 %
  }
#else
  UNUSED (opts);
#endif
}

//----------------------------------------------------------------------------
// Key / encryption setup (reuses the decoder's own keystream builders)
//----------------------------------------------------------------------------

//longest ':' separated field of a key string (strtok based parsers can take any of them as the hex part)
static size_t key_field_max (const char * s)
{
  size_t best = 0;
  while (*s)
  {
    size_t n = strcspn (s, ":");
    if (n > best) best = n;
    s += n;
    if (*s) s++;
  }
  return best;
}

//Hytera over-the-air signalling encryption off, as initState leaves it: no key, no check, no call context
static void hota_reset (dsd_state * state)
{
  state->hota_enc_check = state->hota_key_loaded = state->dmr_is_hota = 0;
  state->hota_bit_shift = 0;
  memset (state->hota_byte_shifts, 0, sizeof(state->hota_byte_shifts));
  memset (state->hota_rc4_key, 0, sizeof(state->hota_rc4_key));
  memset (state->hota_rc4_ks, 0, sizeof(state->hota_rc4_ks));
  memset (state->hota_lc_ctx, 0, sizeof(state->hota_lc_ctx));
  memset (state->hota_ctx_ok, 0, sizeof(state->hota_ctx_ok));
  state->hota_sbrc_idx1[0] = state->hota_sbrc_idx1[1] = -1;
  state->hota_sbrc_idx2[0] = state->hota_sbrc_idx2[1] = -1;
}

static void set_key (dsd_opts * opts, dsd_state * state, int client, jv * cmd)
{
  const char * type = jv_str (cmd, "keytype", "");
  const char * val = jv_str (cmd, "value", "");
  char buf[1024];
  snprintf (buf, sizeof(buf), "%s", val ? val : "");

  //the straight XOR, Vertex 256-bit and Hytera OTA parsers unpack their hex field into fixed
  //buffers (112, 32 and 50 bytes) without checking its length; an OTA key is 16 bytes
  if ((!strcmp (type, "straight") && key_field_max (buf) > 224) || (!strcmp (type, "vertex") && key_field_max (buf) > 64) ||
      (!strcmp (type, "hytera_ota") && key_field_max (buf) > 32))
  {
    cmd_result (client, "key", 0, "Key not set: the %s key value is too long.", type);
    return;
  }

  if (!strcmp (type, "force"))   { state->forced_alg_id = 1; cmd_result (client, "key", 1, "Forcing key priority over ENC identifiers."); return; }
  if (!strcmp (type, "unforce")) { state->forced_alg_id = 0; cmd_result (client, "key", 1, "Key priority forcing off."); return; }

  if (!strcmp (type, "clear"))
  {
    state->K = state->K1 = state->K2 = state->K3 = state->K4 = 0;
    state->R = state->RR = state->H = 0;
    memset (state->A1, 0, sizeof(state->A1)); memset (state->A2, 0, sizeof(state->A2));
    memset (state->A3, 0, sizeof(state->A3)); memset (state->A4, 0, sizeof(state->A4));
    memset (state->aes_key_loaded, 0, sizeof(state->aes_key_loaded));
    state->tyt_ap = state->tyt_bp = state->tyt_ep = state->retevis_ap = 0;
    state->baofeng_ap = state->csi_ee = state->ken_sc = state->any_bp = 0;
    state->straight_ks = state->straight_mod = state->straight_discard = 0;
    state->forced_alg_id = 0; state->keyloader = 0;
    //the key lists' too: packet data takes keys from there by key id with the key loader off
    memset (state->rkey_array, 0, sizeof(state->rkey_array));
    hota_reset (state);
    opts->dmr_mute_encL = 1; opts->dmr_mute_encR = 1;
    cmd_result (client, "key", 1, "All keys cleared.");
    return;
  }

  //Hytera OTA signalling encryption, the value as -H O: takes it: 128:<32 hex>, or 0:0 to treat the
  //signalling as encrypted without a key (it doesn't detect it). Replaces the earlier setting and the
  //call context built with it, and leaves the voice mute alone, as -H O: does
  if (!strcmp (type, "hytera_ota"))
  {
    hota_reset (state);
    //the slots' radio and talkgroup were read under the old setting, and with a wrong key nothing
    //replaces them: the activity log would file every call under the last ones (as at a carrier
    //drop, and with -H O: from the start, they begin at 0)
    state->lastsrc = state->lastsrcR = 0;
    state->lasttg = state->lasttgR = 0;
    hytera_ota_keystream_setup (state, buf);
    if (state->hota_key_loaded) cmd_result (client, "key", 1, "Key set: Hytera OTA signalling.");
    else if (state->hota_enc_check) cmd_result (client, "key", 1, "Hytera OTA check on: it doesn't detect OTA encryption, it treats all signalling as encrypted (CSBKs, PI and data headers are dropped, so control channels don't trunk) and shows calls under pseudo TG 8686868. Use it only on systems known to be OTA-encrypted.");
    else cmd_result (client, "key", 0, "Key not set: Hytera OTA takes 128:<32 hex digits>, or 0:0 for a check without a key.");
    return;
  }

  if (!strcmp (type, "bp"))              // Motorola/DMR Basic Privacy (decimal)
  {
    state->K = strtoull (buf, NULL, 10);
    if (state->K > 255) state->K = 255; //index into BPK[256]
    state->keyloader = 0;
  }
  else if (!strcmp (type, "scrambler"))  // NXDN / dPMR scrambler (decimal)
  {
    //slot 1 only, on purpose for now: since upstream 8106952 -R also sets state->RR, which DMR calls
    //in Kenwood's scrambler (ALG 0x20) use on slot 2. If slot 2 is wanted, set RR = R here as -R does
    state->R = strtoull (buf, NULL, 10);
    if (state->R > 0x7FFF) state->R = 0x7FFF;
    state->keyloader = 0;
  }
  else if (!strcmp (type, "rc4") || !strcmp (type, "des")) // hex
  {
    state->R = strtoull (buf, NULL, 16);
    state->RR = state->R;
    state->keyloader = 0;
  }
  else if (!strcmp (type, "hytera"))     // 10/32/64 char hex
  {
    char * p = buf;
    state->K1 = strtoull (p, &p, 16); state->K2 = strtoull (p, &p, 16);
    state->K3 = strtoull (p, &p, 16); state->K4 = strtoull (p, &p, 16);
    state->H = state->K1; state->keyloader = 0;
  }
  else if (!strcmp (type, "aes"))        // AES-128/256 hex
  {
    char * p = buf;
    state->A1[0] = state->A1[1] = strtoull (p, &p, 16);
    state->A2[0] = state->A2[1] = strtoull (p, &p, 16);
    state->A3[0] = state->A3[1] = strtoull (p, &p, 16);
    state->A4[0] = state->A4[1] = strtoull (p, &p, 16);
    state->aes_key_loaded[0] = state->aes_key_loaded[1] =
      (state->A1[0] || state->A2[0] || state->A3[0] || state->A4[0]) ? 1 : 0;
    state->keyloader = 0;
  }
  else if (!strcmp (type, "tyt_bp"))     { state->tyt_bp = 1; state->H = strtoull (buf, NULL, 16) & 0xFFFF; }
  else if (!strcmp (type, "tyt_ap"))     { tyt_ap_pc4_keystream_creation (state, buf); }
  else if (!strcmp (type, "tyt_ep"))     { tyt_ep_aes_keystream_creation (state, buf); }
  else if (!strcmp (type, "retevis"))    { retevis_rc2_keystream_creation (state, buf); }
  else if (!strcmp (type, "baofeng"))    { baofeng_ap_pc5_keystream_creation (state, buf); }
  else if (!strcmp (type, "anytone"))    { anytone_bp_keystream_creation (state, buf); }
  else if (!strcmp (type, "kenwood"))    { ken_dmr_scrambler_keystream_forced (state, buf); } //-9
  else if (!strcmp (type, "straight"))   { straight_mod_xor_keystream_creation (state, buf); }
  else if (!strcmp (type, "auctus"))     { auctus_keystream_creation (state, buf); }
  else if (!strcmp (type, "vertex"))     { vertex_keystream_setup (state, buf); state->keyloader = 0; }
  else if (!strcmp (type, "csi"))        { parse_raw_user_string (buf, state->static_ks_bits[0]); state->csi_ee = 1; }
  else if (!strcmp (type, "ras"))        { ras_effective_key_creation (state, buf); }
  else { cmd_result (client, "key", 0, "Key not set: unknown key type '%s'.", type); return; }

  //unmute only once a key was actually loaded (an unknown type leaves the mute alone)
  opts->dmr_mute_encL = 0;
  opts->dmr_mute_encR = 0;
  if (state->K == 0 && state->K1 == 0 && state->K2 == 0 && state->K3 == 0 && state->K4 == 0
      && state->R == 0 && state->A1[0] == 0 && !state->tyt_ap && !state->tyt_ep && !state->tyt_bp
      && !state->retevis_ap && !state->baofeng_ap && !state->any_bp && !state->ken_sc
      && !state->straight_ks && !state->csi_ee)
  {
    opts->dmr_mute_encL = 1; opts->dmr_mute_encR = 1;
  }
  cmd_result (client, "key", 1, "Key set: %s.", type);
}

//----------------------------------------------------------------------------
// CSV import from uploaded text (written to a temp file, reusing importers)
//----------------------------------------------------------------------------

static int write_temp (const char * dir, const char * name, const char * text, char * out, size_t outlen, char * err, size_t errlen)
{
  struct stat st;
  if (!dir || !dir[0]) dir = ".";
  if (stat (dir, &st) == -1) mkdir (dir, 0700); //the WAV directory only exists once recording has started
  snprintf (out, outlen, "%s/%s", dir, name);
  FILE * f = fopen (out, "w");
  if (!f)
  {
    snprintf (err, errlen, "Import failed: unable to write %s (%s).", out, strerror (errno));
    return 0;
  }
  if (text) fputs (text, f);
  fclose (f);
  return 1;
}

//rows the group list importer makes of a text: it reads 998 characters at a time and skips the first piece
static size_t csv_rows (const char * text)
{
  size_t n = 0;
  while (*text)
  {
    size_t k = strcspn (text, "\n");
    if (text[k]) k++;
    text += k > 998 ? 998 : k;
    n++;
  }
  return n ? n - 1 : 0;
}

//a P25 bandplan's rows as csv_bandplan_import reads them. It takes the identifier as an array index
//(a negative one too) and passes over rows it can't use, so they are checked here. Returns the number of
//rows, 0 with the reason in err
static int bandplan_rows (const char * text, char * out, size_t n, char * err, size_t errlen)
{
  int rows = 0, line = 0;
  size_t l = (size_t)snprintf (out, n, "IDEN(dec),Base Frequency(Hz),Channel Spacing(Hz),TYPE(FDMA or TDMA)\n");
  for (; *text; text += strcspn (text, "\n"), text += *text == '\n')
  {
    char row[200], type[8] = "";
    long iden = -1, step = 0;
    long long base = 0;
    line++;
    snprintf (row, sizeof(row), "%.*s", (int)strcspn (text, "\r\n"), text);
    if (!row[strspn (row, " \t,")]) continue;
    if (line == 1 && !isdigit ((unsigned char)row[strspn (row, " \t")])) continue; //the header
    int f = sscanf (row, " %ld , %lld , %ld , %7[0-9A-Za-z]", &iden, &base, &step, type);
    const char * t = !strcasecmp (type, "FDMA") ? "FDMA" : (!strcasecmp (type, "TDMA") ? "TDMA" : (!strcasecmp (type, "4SLOT") ? "4SLOT" : NULL));
    const char * bad = f < 4 ? "needs identifier, base frequency in Hz, spacing in Hz and FDMA or TDMA" :
                       iden < 0 || iden > 15 ? "the identifier goes from 0 to 15" :
                       base < 1000000 || base > 6000000000LL ? "the base frequency is in Hz, e.g. 851006250" :
                       step <= 0 || step > 127875 || step % 125 ? "the spacing is in Hz, a multiple of 125, e.g. 6250 or 12500" :
                       !t ? "the type is FDMA or TDMA" : NULL;
    if (!bad && rows == 64) bad = "too many rows";
    if (bad)
    {
      snprintf (err, errlen, "Not imported, line %d: %s.", line, bad);
      return 0;
    }
    l += (size_t)snprintf (out + l, n - l, "%ld,%lld,%ld,%s\n", iden, base, step, t);
    rows++;
  }
  if (!rows) snprintf (err, errlen, "Not imported: there are no rows.");
  return rows;
}

//the P25 channel plan as at start: empty, and filled in by the system's own identifiers
static void bandplan_clear (dsd_opts * opts, dsd_state * state)
{
  opts->bandplan_file[0] = 0;
  state->p25_custom_bandplan = 0;
  memset (state->p25_chan_tdma, 0, sizeof(state->p25_chan_tdma));
  memset (state->p25_chan_type, 0, sizeof(state->p25_chan_type));
  memset (state->p25_trans_off, 0, sizeof(state->p25_trans_off));
  memset (state->p25_chan_spac, 0, sizeof(state->p25_chan_spac));
  memset (state->p25_base_freq, 0, sizeof(state->p25_base_freq));
}

static void load_csv (dsd_opts * opts, dsd_state * state, int client, jv * cmd)
{
  const char * kind = jv_str (cmd, "kind", "");
  const char * text = jv_str (cmd, "text", "");
  const char * what = !strcmp (kind, "channel") || !strcmp (kind, "group") ? kind : (!strncmp (kind, "bandplan", 8) ? "bandplan" : "keycsv");
  char path[1200], err[1400];
  const char * dir = W.opts->wav_out_dir;

  if (!strcmp (kind, "channel"))
  {
    if (!write_temp (dir, "web_channel_map.csv", text, path, sizeof(path), err, sizeof(err))) cmd_result (client, what, 0, "%s", err);
    else
    {
      snprintf (opts->chan_in_file, sizeof(opts->chan_in_file), "%s", path);
      memset (state->trunk_chan_map, 0, sizeof(state->trunk_chan_map));
      memset (state->trunk_lcn_freq, 0, sizeof(state->trunk_lcn_freq));
      state->lcn_freq_count = 0;
      csvChanImport (opts, state);
      int n = 0; //channels in the map (the LCN list next to it stops when it is full)
      for (size_t i = 0; i < sizeof(state->trunk_chan_map) / sizeof(state->trunk_chan_map[0]); i++)
        if (state->trunk_chan_map[i]) n++;
      cmd_result (client, what, 1, "Imported channel map (%d channels).", n);
    }
  }
  else if (!strcmp (kind, "group"))
  {
    if (csv_rows (text) > GROUP_ARRAY_MAX)
      cmd_result (client, what, 0, "Not imported: %zu rows, the decoder holds %d.", csv_rows (text), GROUP_ARRAY_MAX);
    else if (!write_temp (dir, "web_group.csv", text, path, sizeof(path), err, sizeof(err))) cmd_result (client, what, 0, "%s", err);
    else
    {
      snprintf (opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
      //a row that leaves its mode or name out would keep the old list's
      memset (state->group_array, 0, (state->group_tally < GROUP_ARRAY_MAX ? state->group_tally : GROUP_ARRAY_MAX) * sizeof(groupinfo));
      state->group_tally = 0;
      csvGroupImport (opts, state);
      web_groups_reset ();
      cmd_result (client, what, 1, "Imported group list (%u groups).", state->group_tally);
    }
  }
  else if (!strcmp (kind, "bandplan"))
  {
    char rows[4096];
    int n = bandplan_rows (text, rows, sizeof(rows), err, sizeof(err));
    if (!n || !write_temp (dir, "web_bandplan.csv", rows, path, sizeof(path), err, sizeof(err))) cmd_result (client, what, 0, "%s", err);
    else
    {
      bandplan_clear (opts, state);
      snprintf (opts->bandplan_file, sizeof(opts->bandplan_file), "%s", path);
      csv_bandplan_import (opts, state);
      web_bandplan_reset ();
      cmd_result (client, what, 1, "Imported bandplan (%d row%s). The system's own is ignored.", n, n == 1 ? "" : "s");
    }
  }
  else if (!strcmp (kind, "bandplan_off"))
  {
    int on = state->p25_custom_bandplan;
    if (on) { bandplan_clear (opts, state); web_bandplan_reset (); }
    cmd_result (client, what, 1, on ? "Bandplan dropped. The system's own fills in as it is heard." : "No bandplan is imported.");
  }
  else if (!strcmp (kind, "keys_dec"))
  {
    if (!write_temp (dir, "web_keys_dec.csv", text, path, sizeof(path), err, sizeof(err))) cmd_result (client, what, 0, "%s", err);
    else
    {
      //OTAR adds the keys it unwraps to key_in_file as hex rows: keep the hex list's name there (like -k after -K)
      char hex_file[sizeof(opts->key_in_file)];
      memcpy (hex_file, opts->key_in_file, sizeof(hex_file));
      snprintf (opts->key_in_file, sizeof(opts->key_in_file), "%s", path);
      csvKeyImportDec (opts, state);
      memcpy (opts->key_in_file, hex_file, sizeof(hex_file));
      state->keyloader = 1;
      opts->dmr_mute_encL = 0; opts->dmr_mute_encR = 0;
      cmd_result (client, what, 1, "Imported decimal key list.");
    }
  }
  else if (!strcmp (kind, "keys_hex"))
  {
    if (!write_temp (dir, "web_keys_hex.csv", text, path, sizeof(path), err, sizeof(err))) cmd_result (client, what, 0, "%s", err);
    else
    {
      snprintf (opts->key_in_file, sizeof(opts->key_in_file), "%s", path);
      csvKeyImportHex (opts, state);
      state->keyloader = 1;
      opts->dmr_mute_encL = 0; opts->dmr_mute_encR = 0;
      cmd_result (client, what, 1, "Imported hex key list.");
    }
  }
}

static void send_hello (dsd_opts * opts, int client)
{
  jb b; jb_init (&b);
  jb_obj (&b, NULL);
  jb_str (&b, "type", "hello");
  jb_str (&b, "version", GIT_TAG);
  jb_bool (&b, "password", W.password[0] != 0);
  if (web_client_authed (client)) jb_str (&b, "token", web_session_token ()); //unlocks downloads, not before the password
  jb_bool (&b, "rtl", opts->audio_in_type == 3);
  jb_str (&b, "wav_dir", opts->wav_out_dir);
  jb_obj_end (&b);
  web_send (client, WEB_KIND_CTRL, WS_OP_TEXT, b.buf, b.len);
  jb_free (&b);
}

//call recordings and the per-call WAV folder, for the Recordings window
static void send_recordings (dsd_opts * opts, int client)
{
  jb b; jb_init (&b);
  web_rec_list (opts, &b);
  if (b.buf) web_send (client, WEB_KIND_CTRL, WS_OP_TEXT, b.buf, b.len);
  jb_free (&b);
}

//----------------------------------------------------------------------------
// Apply one command (decoder thread)
//----------------------------------------------------------------------------

static void apply_command (dsd_opts * opts, dsd_state * state, int client, jv * cmd)
{
  const char * c = jv_str (cmd, "cmd", "");

  if (!strcmp (c, "_connect"))
  {
    send_hello (opts, client);
    web_log ("Client connected.");
    return;
  }
  if (!strcmp (c, "_disconnect")) return;

  if (!strcmp (c, "auth"))
  {
    const char * pw = jv_str (cmd, "password", "");
    int ok = (W.password[0] == 0) || (strcmp (pw, W.password) == 0);
    web_set_authed (client, ok);
    char msg[128];
    int n = snprintf (msg, sizeof(msg), "{\"type\":\"auth\",\"ok\":%s}", ok ? "true" : "false");
    web_send (client, WEB_KIND_CTRL, WS_OP_TEXT, msg, (size_t)n);
    if (ok) send_hello (opts, client);
    return;
  }

  //everything past here requires auth
  if (!web_client_authed (client)) return;

  if (!strcmp (c, "subscribe"))
  {
    uint32_t s = 0;
    if (jv_bool (cmd, "fft", 0)) s |= WEB_SUB_FFT;
    if (jv_bool (cmd, "audio", 0)) s |= WEB_SUB_AUDIO;
    if (jv_bool (cmd, "console", 0)) s |= WEB_SUB_CONSOLE;
    if (jv_bool (cmd, "events", 0)) s |= WEB_SUB_EVENTS;
    web_set_subs (client, s);
  }
  else if (!strcmp (c, "tune") || !strcmp (c, "snap"))
  {
    long f = (long)jv_int (cmd, "freq", 0);
    if (f > 0)
    {
      bs_stop (opts, state, " (tuned by hand)");
      sc_stop (" (tuned by hand)");
      trunk_stop (opts, state, 0, " (tuned by hand)"); //it would hunt its way back to the control channel
      peak_cancel (); //steps or a seek not done yet would go on from here
      retune (opts, state, f);
    }
  }
  else if (!strcmp (c, "peak"))
  {
    int d = (int)jv_int (cmd, "dir", 0);
    if (opts->audio_in_type != 3) cmd_result (client, "peak", 0, "Previous and Next need the RTL-SDR input, the only one with a spectrum.");
    else if (d)
    {
      //a tune by hand: the scans and trunking stop now, or their hops would leave the step no
      //settled spectrum to search
      bs_stop (opts, state, " (tuned by hand)");
      sc_stop (" (tuned by hand)");
      trunk_stop (opts, state, 0, " (tuned by hand)");
      W.sk_dir = 0; //a seek stops here, the step goes on from where it got to
      if (W.pk_steps == 0) { W.pk_t = spectrum_now (); W.pk_sum.frames = 0; } //spectra from after the press
      W.pk_steps += d > 0 ? 1 : -1;
      if (W.pk_steps > 4) W.pk_steps = 4;
      if (W.pk_steps < -4) W.pk_steps = -4;
      W.pk_client = client;
    }
  }
  else if (!strcmp (c, "seek"))
  {
    int d = (int)jv_int (cmd, "dir", 0);
    if (d) d = d > 0 ? 1 : -1;
    if (opts->audio_in_type != 3) cmd_result (client, "peak", 0, "Seek needs the RTL-SDR input, the only one with a spectrum.");
    else if (d && d == W.sk_dir) //the same button again
    {
      W.sk_dir = 0;
      cmd_result (client, "peak", 1, "Seek stopped at %.6f MHz.", current_freq (opts) / 1e6);
    }
    else if (d) //the other one turns it round
    {
      bs_stop (opts, state, " (tuned by hand)");
      sc_stop (" (tuned by hand)");
      trunk_stop (opts, state, 0, " (tuned by hand)");
      W.pk_steps = 0;
      W.sk_dir = d;
      W.sk_hops = 0;
      W.sk_client = client;
      W.pk_t = spectrum_now ();
      W.pk_sum.frames = 0; //spectra from after the press
    }
  }
  else if (!strcmp (c, "seek_until"))
  {
    W.sk_until = jv_bool (cmd, "enable", 0);
  }
  else if (!strcmp (c, "mode"))
  {
    bs_stop (opts, state, " (decoder chosen by hand)");
    sc_stop (" (decoder chosen by hand)");
    if (select_decoder (opts, state, jv_str (cmd, "mode", "auto")) < 0)
      cmd_result (client, "mode", 0, "Broadcast FM needs IQ from the RTL-SDR (-i rtl or -i rtltcp); the decoder stays %s.", opts->output_name);
    else if (W.wfm)
    {
      web_wfm_info fm;
      wfm_get (&fm);
      cmd_reply (client, "mode", 1, fm.running ? "Broadcast FM: 200 kHz around the tuned frequency, from the RTL's IQ. No squelch."
                                               : "Broadcast FM: unable to start its thread.");
    }
    else cmd_reply (client, "mode", 1, "");
  }
  else if (!strcmp (c, "modulation"))
  {
    set_modulation (opts, state, jv_str (cmd, "mod", "c4fm"));
  }
  else if (!strcmp (c, "inversion"))
  {
    int inv = jv_bool (cmd, "inverted", 0);
    opts->inverted_dmr = inv; opts->inverted_dpmr = inv;
    opts->inverted_x2tdma = inv; opts->inverted_ysf = inv; opts->inverted_nxdn = inv;
  }
  else if (!strcmp (c, "gain"))
  {
    if (jv_has (cmd, "digital"))
    {
      float g = (float)jv_num (cmd, "digital", 0);
      opts->audio_gain = g; opts->audio_gainR = g;
      if (g > 0) { state->aout_gain = g; state->aout_gainR = g; }
      else { state->aout_gain = 25; state->aout_gainR = 25; }
    }
    if (jv_has (cmd, "analog"))
    {
      float g = (float)jv_num (cmd, "analog", 0);
      if (g < 0) g = 0;
      if (g > 100) g = 100;
      opts->audio_gainA = g;
    }
  }
  else if (!strcmp (c, "rtl"))
  {
    if (jv_has (cmd, "gain"))
    {
      //0 = hardware AGC (the tuner runs its own LNA / mixer gain), otherwise a manual LNA gain in dB;
      //get_rtlsdr_sample applies it, the tuner snaps a manual gain to the nearest step it supports
      int g = (int)jv_int (cmd, "gain", 0);
      if (g < 0) g = 0;
      if (g > 60) g = 60;
      if (g) W.gain_manual = g;
      if (g != opts->rtl_gain_value)
      {
        if (g) web_log ("RTL LNA gain %d dB (manual).", g);
        else web_log ("RTL hardware AGC on.");
        sq_restart ();
      }
      opts->rtl_gain_value = g;
      opts->rtl_gain_actual = 0;
    }
    if (jv_has (cmd, "ppm")) opts->rtlsdr_ppm_error = (int)jv_int (cmd, "ppm", 0);
    if (jv_has (cmd, "vol")) { int v = (int)jv_int (cmd, "vol", 2); if (v < 1) v = 1; if (v > 3) v = 3; opts->rtl_volume_multiplier = v; }
    if (jv_has (cmd, "sql_margin"))
    {
      int m = (int)jv_int (cmd, "sql_margin", SQ_MARGIN);
      W.sq_margin = m < 0 ? 0 : (m > 30 ? 30 : m);
      if (W.sq_auto && W.sq_floor > 0 && W.bs_state == BS_OFF) sq_set (opts, sq_level (W.sq_floor));
    }
    if (jv_has (cmd, "sql_auto"))
    {
      //Auto floor needs the spectrum, so the RTL input
      int on = jv_bool (cmd, "sql_auto", 1) && opts->audio_in_type == 3;
      if (on != W.sq_auto)
      {
        if (on) web_log ("Squelch: Auto floor on, %d dB over the noise floor.", W.sq_margin);
        else web_log ("Squelch: Auto floor off, holding %d.", opts->rtl_squelch_level);
      }
      W.sq_auto = on;
      if (on && W.sq_floor > 0 && W.bs_state == BS_OFF) sq_set (opts, sq_level (W.sq_floor));
    }
    if (jv_has (cmd, "squelch"))
    {
      //a level by hand turns Auto floor off; during a band scan it is the one put back after it
      int sq = (int)jv_int (cmd, "squelch", 0);
      char m[96];
      snprintf (m, sizeof(m), W.sq_auto ? "Squelch %d, Auto floor off." : "Squelch %d.", sq);
      if (W.sq_auto) web_log ("%s", m); //the arrows send a level at every step: the log only gets the switch
      cmd_reply (client, "sql", 1, m);
      W.sq_auto = 0;
      sq_set (opts, sq);
      if (W.bs_state != BS_OFF) W.bs_saved_sql = sq;
    }
    if (jv_bool (cmd, "sql_chan", 0) && opts->audio_in_type == 3)
    {
      //the tuned frequency's quiet level plus the margin, once
      float r = W.sq_chan > 0 ? W.sq_chan : (float)opts->rtl_rms;
      if (W.bs_state != BS_OFF) cmd_result (client, "sql", 0, "Channel floor: not while the band scan runs.");
      else if (r <= 0) cmd_result (client, "sql", 0, "Channel floor: no level measured on this frequency yet.");
      else
      {
        W.sq_auto = 0;
        sq_set (opts, sq_level (r));
        if (W.sq_floor > 0 && r > 2.0f * W.sq_floor)
          cmd_result (client, "sql", 1, "Squelch %d from this frequency (%.0f RMS, %.0f dB over the noise floor: probably a signal on it), Auto floor off.",
                   opts->rtl_squelch_level, r, 20.0 * log10 (r / W.sq_floor));
        else cmd_result (client, "sql", 1, "Squelch %d from this frequency (%.0f RMS), Auto floor off.", opts->rtl_squelch_level, r);
      }
    }
    if (jv_has (cmd, "bw"))
    {
      //the bandwidths -i rtl takes; the stream reads it once when it opens, so apply it live
      int b = (int)jv_int (cmd, "bw", 12);
      if (b == 4 || b == 6 || b == 8 || b == 12 || b == 16 || b == 24)
      {
        if (b != opts->rtl_bandwidth) sq_restart ();
#ifdef USE_RTLSDR
        if (opts->audio_in_type == 3 && opts->rtl_started == 1 && b != opts->rtl_bandwidth)
          rtl_dev_set_bandwidth (opts, b);
#endif
        opts->rtl_bandwidth = b;
      }
    }
#ifdef USE_RTLSDR
    if (jv_has (cmd, "rate") && opts->audio_in_type == 3)
    {
      long long r = (long long)jv_int (cmd, "rate", 0);
      if (r < 0 || r > 3200000) r = 0;
      bs_stop (opts, state, " (sample rate changed)"); //its windows are sized for the old span
      uint32_t got = rtl_dev_set_rate (opts, (uint32_t)r);
      sq_restart ();
      web_log ("RTL sample rate %.3f MSPS%s", got / 1e6, r ? "" : " (default)");
    }
    if (jv_has (cmd, "dagc"))
    {
      //RTL2832 digital AGC, independent of the tuner AGC; it raises noise to the same level as
      //signals, so the RMS squelch can't tell them apart while it is on
      int on = jv_bool (cmd, "dagc", 0);
      if (on != opts->rtl_digital_agc)
      {
        if (opts->audio_in_type == 3 && opts->rtl_started == 1) rtl_dev_set_agc (opts, on);
        else opts->rtl_digital_agc = on; //applied when the stream opens
        sq_restart ();
        web_log ("RTL digital AGC %s.", on ? "on" : "off");
      }
    }
#endif
  }
  else if (!strcmp (c, "trunk"))
  {
    if (!jv_bool (cmd, "enable", 0)) trunk_stop (opts, state, 1, "");
    else
    {
      opts->p25_trunk = 1;
      bs_stop (opts, state, " (trunking enabled)");
      sc_stop (" (trunking enabled)");
      peak_cancel ();
      opts->scanner_mode = 0;
      update_analog (opts, state); //no analog fallback while trunking
      web_log ("Trunking enabled");
    }
  }
  else if (!strcmp (c, "trunk_start"))
  {
    trunk_start (opts, state);
  }
  else if (!strcmp (c, "trunk_stop"))
  {
    trunk_stop (opts, state, 1, "");
  }
  else if (!strcmp (c, "trunk_skip"))
  {
    if (opts->p25_trunk && opts->p25_is_tuned)
    {
      int blocked = web_trunk_skip (opts, state);
      if (state->p25_cc_freq) return_to_cc (opts, state);
      web_log (blocked ? "Call skipped, back to the control channel." : "Back to the control channel.");
    }
  }
  else if (!strcmp (c, "tg_mode"))
  {
    web_tg_mode (jv_int (cmd, "id", 0), jv_str (cmd, "mode", ""));
  }
  else if (!strcmp (c, "tg_name"))
  {
    web_tg_name (jv_int (cmd, "id", 0), jv_str (cmd, "name", ""));
  }
  else if (!strcmp (c, "scanner"))
  {
    opts->scanner_mode = jv_bool (cmd, "enable", 0);
    if (opts->scanner_mode) bs_stop (opts, state, " (scanner enabled)");
    if (opts->scanner_mode) sc_stop (" (scanner enabled)");
    if (opts->scanner_mode) opts->p25_trunk = 0;
    web_log ("Scanner %s", opts->scanner_mode ? "enabled" : "disabled");
  }
  else if (!strcmp (c, "trunk_opts"))
  {
    if (jv_has (cmd, "group")) opts->trunk_tune_group_calls = jv_bool (cmd, "group", 1);
    if (jv_has (cmd, "private")) opts->trunk_tune_private_calls = jv_bool (cmd, "private", 1);
    if (jv_has (cmd, "data")) opts->trunk_tune_data_calls = jv_bool (cmd, "data", 0);
    if (jv_has (cmd, "enc")) opts->trunk_tune_enc_calls = jv_bool (cmd, "enc", 1);
    if (jv_has (cmd, "allow_list")) opts->trunk_use_allow_list = jv_bool (cmd, "allow_list", 0);
  }
  else if (!strcmp (c, "hangtime"))
  {
    float t = (float)jv_num (cmd, "seconds", 1.0);
    if (t < 0) t = 0;
    if (t > 30) t = 30;
    opts->trunk_hangtime = t;
  }
  else if (!strcmp (c, "tg_hold"))
  {
    state->tg_hold = (uint32_t)jv_int (cmd, "tg", 0);
  }
  else if (!strcmp (c, "slots"))
  {
    if (jv_has (cmd, "slot1")) opts->slot1_on = jv_bool (cmd, "slot1", 1);
    if (jv_has (cmd, "slot2")) opts->slot2_on = jv_bool (cmd, "slot2", 1);
  }
  else if (!strcmp (c, "filters"))
  {
    if (jv_has (cmd, "lpf")) opts->use_lpf = jv_bool (cmd, "lpf", 0);
    if (jv_has (cmd, "hpf")) opts->use_hpf = jv_bool (cmd, "hpf", 1);
    if (jv_has (cmd, "pbf")) opts->use_pbf = jv_bool (cmd, "pbf", 1);
    if (jv_has (cmd, "hpfd")) opts->use_hpf_d = jv_bool (cmd, "hpfd", 1);
  }
  else if (!strcmp (c, "payload"))
  {
    opts->payload = jv_bool (cmd, "enable", 0);
  }
  else if (!strcmp (c, "monitor"))
  {
    W.user_monitor = jv_bool (cmd, "enable", 0);
    update_analog (opts, state);
  }
  else if (!strcmp (c, "setmod_bw"))
  {
    int b = (int)jv_int (cmd, "hz", 0);
    if (b > 25000) b = 25000;
    if (b < 0) b = 0;
    opts->setmod_bw = b;
  }
  else if (!strcmp (c, "p2_params"))
  {
    state->p2_wacn = (unsigned long long)jv_int (cmd, "wacn", 0) & 0xFFFFF;
    state->p2_sysid = (unsigned long long)jv_int (cmd, "sysid", 0) & 0xFFF;
    state->p2_cc = (unsigned long long)jv_int (cmd, "cc", 0) & 0xFFF;
    state->p2_hardset = (state->p2_wacn && state->p2_sysid && state->p2_cc) ? 1 : 0;
    if (state->p2_hardset)
      cmd_result (client, "p2", 1, "Phase 2 parameters set: WACN %05llX, SYS %03llX, CC %03llX.", state->p2_wacn, state->p2_sysid, state->p2_cc);
    else if (!state->p2_wacn && !state->p2_sysid && !state->p2_cc)
      cmd_result (client, "p2", 1, "Phase 2 parameters cleared: the decoder learns them from the system.");
    else cmd_result (client, "p2", 0, "Not set: WACN, SYS and CC are all needed.");
  }
  else if (!strcmp (c, "key"))
  {
    set_key (opts, state, client, cmd);
  }
  else if (!strcmp (c, "csv"))
  {
    load_csv (opts, state, client, cmd);
  }
  else if (!strcmp (c, "reset_events"))
  {
    for (uint8_t i = 0; i < 2; i++) init_event_history (&state->event_history_s[i], 0, 255);
  }
  else if (!strcmp (c, "activity"))
  {
    web_act_send (client);
  }
  else if (!strcmp (c, "activity_clear"))
  {
    web_act_clear ();
  }
  else if (!strcmp (c, "return_cc"))
  {
    if (opts->p25_trunk && state->p25_cc_freq) { return_to_cc (opts, state); web_log ("Return to control channel."); }
  }
  else if (!strcmp (c, "cycle"))
  {
    bs_stop (opts, state, " (tuned by hand)");
    sc_stop (" (tuned by hand)");
    //manual forward channel cycle (scanner / trunk list)
    if (state->lcn_freq_roll >= state->lcn_freq_count) state->lcn_freq_roll = 0;
    if (state->trunk_lcn_freq[state->lcn_freq_roll] != 0)
      do_tune (opts, state, state->trunk_lcn_freq[state->lcn_freq_roll]);
    state->lcn_freq_roll++;
  }
  else if (!strcmp (c, "per_call_wav"))
  {
    //wav_out_f is the -w file when static_wav_file is set, and a second enable would
    //reopen (and leak) the files of the recording already running
    int on = jv_bool (cmd, "enable", 0);
    if (opts->static_wav_file == 1)
      cmd_result (client, "wav", 0, "Per-call WAV recording is not available while writing a single WAV file (-w).");
    else if (on == opts->dmr_stereo_wav)
      cmd_result (client, "wav", 1, "Per-call WAV recording is already %s.", on ? "on" : "off");
    else if (on)
    {
      struct stat st;
      if (stat (opts->wav_out_dir, &st) == -1) mkdir (opts->wav_out_dir, 0700);
      srand (time (NULL));
      opts->wav_out_f = open_wav_file (opts->wav_out_dir, opts->wav_out_file, 8000, 0);
      opts->wav_out_fR = open_wav_file (opts->wav_out_dir, opts->wav_out_fileR, 8000, 0);
      opts->dmr_stereo_wav = 1;
      cmd_result (client, "wav", 1, "Per-call WAV recording enabled.");
    }
    else
    {
      if (opts->wav_out_f) opts->wav_out_f = close_and_rename_wav_file (opts->wav_out_f, opts->wav_out_file, opts->wav_out_dir, opts->wav_custom_tag, &state->event_history_s[0]);
      if (opts->wav_out_fR) opts->wav_out_fR = close_and_rename_wav_file (opts->wav_out_fR, opts->wav_out_fileR, opts->wav_out_dir, opts->wav_custom_tag, &state->event_history_s[1]);
      opts->wav_out_file[0] = 0; opts->wav_out_fileR[0] = 0; opts->dmr_stereo_wav = 0;
      cmd_result (client, "wav", 1, "Per-call WAV recording disabled.");
    }
  }
  else if (!strcmp (c, "spectrum"))
  {
    int fft = (int)jv_int (cmd, "fft", 0);
    int fps = (int)jv_int (cmd, "fps", 0);
    int avg = (int)jv_int (cmd, "avg", 0);
    spectrum_configure (fft, fps, avg);
  }
  else if (!strcmp (c, "auto_tune"))
  {
    W.auto_tune = jv_bool (cmd, "enable", 0);
    if (W.auto_tune) bs_stop (opts, state, " (auto-tune enabled)");
    if (W.auto_tune) sc_stop (" (auto-tune enabled)");
    W.at_lock = 0; W.at_sum.frames = 0; //it starts over: the carrier within reach of where it is now
    web_log ("Auto-tune %s", W.auto_tune ? "enabled" : "disabled");
  }
  else if (!strcmp (c, "auto_decode"))
  {
    int on = jv_bool (cmd, "enable", 0);
    if (on) bs_stop (opts, state, " (auto-decode enabled)");
    sc_stop (on ? " (auto-decode enabled)" : " (auto-decode switched off)"); //each bookmark sets it
    ad_enable (opts, state, on);
  }
  else if (!strcmp (c, "bscan_start"))
  {
    bs_start (opts, state, cmd);
  }
  else if (!strcmp (c, "bscan_stop"))
  {
    bs_stop (opts, state, "");
  }
  else if (!strcmp (c, "bscan_continue"))
  {
    if (W.bs_state == BS_FIXED)
    {
      web_log ("Band scan: continuing.");
      bs_next_peak (opts, state);
    }
  }
  else if (!strcmp (c, "bscan_opts"))
  {
    //settings that can change while a scan runs
    if (jv_has (cmd, "keep_going")) W.bs_keep_going = jv_bool (cmd, "keep_going", 0);
    if (jv_has (cmd, "skip_known")) W.bs_skip_known = jv_bool (cmd, "skip_known", 1);
    if (jv_has (cmd, "exclude"))
    {
      bs_set_excl (jv_get (cmd, "exclude"));
      //the carrier it is on just got excluded: drop it (unsaved) and move on
      int on_carrier = W.bs_state == BS_PROBE || W.bs_state == BS_FOUND || W.bs_state == BS_FIXED;
      long long f = !on_carrier ? 0 : (W.bs_state == BS_FIXED ? W.bs_last_freq : W.bs_peaks[W.bs_peak_idx].freq);
      if (on_carrier && bs_excluded (f, f))
      {
        web_log ("Band scan: %.6f MHz excluded, moving on.", f / 1e6);
        bs_next_peak (opts, state);
      }
    }
    if (jv_has (cmd, "threshold"))
    {
      float t = (float)jv_num (cmd, "threshold", 10);
      W.bs_thr_db = t < 4 ? 4 : (t > 40 ? 40 : t);
    }
    //Exclude & continue after the scan was stopped (any manual tune or decoder change stops it):
    //start it again, on the same bands it picks up at the window where it stopped
    if (jv_bool (cmd, "resume", 0) && W.bs_state == BS_OFF) bs_start (opts, state, cmd);
  }
  else if (!strcmp (c, "auto_analog"))
  {
    W.auto_analog = jv_bool (cmd, "enable", 1);
    if (!W.auto_analog) W.ad_analog = 0; //no analog verdict without the fallback
    update_analog (opts, state);
    web_log ("Analog fallback in AUTO / auto-decode %s", W.auto_analog ? "enabled" : "disabled");
  }
  else if (!strcmp (c, "bmscan_start"))
  {
    sc_start (opts, state, cmd);
  }
  else if (!strcmp (c, "bmscan_stop"))
  {
    sc_stop ("");
  }
  else if (!strcmp (c, "bmscan_opts"))
  {
    sc_opts (cmd); //Hang, also for the next start
  }
  else if (!strcmp (c, "bmscan_hold"))
  {
    int on = jv_bool (cmd, "on", 1);
    if (W.sc_state != SC_OFF && on != W.sc_held)
    {
      W.sc_held = on;
      if (on) web_log ("Bookmark scan: holding on %s.", W.sc_bm.name);
      else
      {
        //released: it gets its dwell and hang again from now, so it doesn't leave at once
        W.sc_check = W.sc_open = W.sc_last = spectrum_now ();
        web_log ("Bookmark scan: released, scanning on.");
      }
    }
  }
  else if (!strcmp (c, "bmscan_skip"))
  {
    //leave it now, and pass it over until it is found quiet
    if (W.sc_state != SC_OFF)
    {
      W.sc_held = 0;
      sc_skip_set (W.sc_bm.id, 1);
      sc_next (opts, state);
    }
  }
  else if (!strcmp (c, "bm_tune"))
  {
    web_bookmark bm;
    if (bm_get ((int)jv_int (cmd, "id", 0), &bm))
    {
      bs_stop (opts, state, " (bookmark tuned)");
      sc_stop (" (bookmark tuned)");
      trunk_stop (opts, state, 0, " (bookmark tuned)");
      peak_cancel ();
      tune_bookmark (opts, state, &bm);
    }
  }
  else if (bm_command (client, c, cmd))
  {
    //bookmark list / save / delete / import
  }
  else if (web_settings_command (client, c, cmd))
  {
    //the band scan's and the bookmark scan's settings
  }
  else if (!strcmp (c, "auto_key"))
  {
    W.auto_key = jv_bool (cmd, "enable", 0);
    W.ak_locked = 0; W.ak_found = 0; W.ak_cand = 0; W.ak_hits = 0; W.ak_checked = 0; W.ak_pdu = 0;
    if (W.auto_key)
    {
      state->keyloader = 0; //don't let the CSV keyloader overwrite our candidate
      opts->dmr_mute_encL = 1; opts->dmr_mute_encR = 1; //stay muted until we lock a key
      web_log ("Auto-key: hunting the DMR Basic Privacy key (it shows in the pauses of encrypted voice and in Motorola data packet headers)...");
    }
    else web_log ("Auto-key disabled.");
  }
  else if (!strcmp (c, "scan_set"))
  {
    //packed, so the cycle (which wraps at lcn_freq_count) reaches every entry
    jv * arr = jv_get (cmd, "freqs");
    const int max = (int)(sizeof(state->trunk_lcn_freq) / sizeof(state->trunk_lcn_freq[0]));
    int dropped = 0;
    memset (state->trunk_lcn_freq, 0, sizeof(state->trunk_lcn_freq));
    state->lcn_freq_count = 0;
    for (jv * e = jv_first (arr); e; e = e->next)
    {
      long f = (long)jv_val (e);
      if (f <= 0) continue;
      if (state->lcn_freq_count < max) state->trunk_lcn_freq[state->lcn_freq_count++] = f;
      else dropped++;
    }
    state->lcn_freq_roll = 0;
    if (dropped) cmd_result (client, "scanlist", 0, "Scan list set (%d freqs, %d past the limit of %d left out).", state->lcn_freq_count, dropped, max);
    else cmd_result (client, "scanlist", 1, "Scan list set (%d freqs).", state->lcn_freq_count);
  }
  else if (!strcmp (c, "list_recordings"))
  {
    send_recordings (opts, client);
  }
  else if (!strcmp (c, "rec_calls"))
  {
    int on = jv_bool (cmd, "enable", 1);
    if (on != web_rec_enabled ())
    {
      web_rec_set (on);
      web_log ("Call recording %s.", on ? "on: calls are recorded until DSD-FME exits" : "off");
    }
  }
  else if (!strcmp (c, "rec_keep"))
  {
    char out[1200];
    uint32_t id = (uint32_t)jv_int (cmd, "id", 0);
    if (web_rec_keep (opts, id, out, sizeof(out)) == 0)
    {
      cmd_result (client, "rec", 1, "Recording kept as %s/%s.", opts->wav_out_dir, out);
      jb b; jb_init (&b);
      jb_obj (&b, NULL);
      jb_str (&b, "type", "rec_kept");
      jb_int (&b, "id", id);
      jb_str (&b, "name", out);
      jb_obj_end (&b);
      web_broadcast (WEB_KIND_CTRL, WS_OP_TEXT, b.buf, b.len, 0);
      jb_free (&b);
    }
    else cmd_result (client, "rec", 0, "Recording not kept: %s.", out);
    send_recordings (opts, client);
  }
  else if (!strcmp (c, "rec_delete"))
  {
    const char * area = jv_str (cmd, "area", ""), * name = jv_str (cmd, "name", "");
    if (web_rec_delete (opts, area, name)) cmd_result (client, "rec", 1, "Recording %s deleted.", name);
    else cmd_result (client, "rec", 0, "Recording %s not deleted: it is not there, or still being written.", name);
    send_recordings (opts, client);
  }
  else if (!strcmp (c, "get_status"))
  {
    W.last_status = 0; //force a push this poll
  }
}

//----------------------------------------------------------------------------
// Auto key-hunt for DMR Basic Privacy (small 255-key space)
//
// Basic Privacy XORs the first 48 bits of every AMBE frame with one fixed mask
// derived from a 1-byte key number via the BPK[] table. The AMBE FEC is checked
// on the ciphered bits, before that, so voice decode errors say nothing about
// the key. Known plaintext does: in speech pauses the vocoder sends the AMBE+2
// silence frame, which BP ciphers like any other, so ciphertext ^ silence is
// the mask itself. A key is applied once two such frames point at the same one
// (a 48-bit match by chance is out of the question). Strong ciphers (AES/DES/
// RC4) are not searchable and are intentionally excluded.
//----------------------------------------------------------------------------

#define AK_SILENCE 0xF801A99F8CE080ULL //AMBE+2 silence, ambe_d[0..48] from bit 55 down (as in dsd_mbe.c)

//does the given slot currently carry an undecrypted Basic Privacy voice frame? (the same
//test processMbeFrame applies before it deciphers BP)
static int slot_is_bp_enc (dsd_state * state, int slot)
{
  if (slot == 0)
    return (state->dmrburstL == 16 && (state->dmr_so & 0x40) && state->dmr_fid == 0x10 && state->payload_keyid == 0);
  return (state->dmrburstR == 16 && (state->dmr_soR & 0x40) && state->dmr_fidR == 0x10 && state->payload_keyidR == 0);
}

//no key or scrambler of any kind currently applied (so ambe_d is still ciphered)
static int no_key_applied (dsd_state * state)
{
  return (state->K == 0 && state->any_bp == 0 && state->ken_sc == 0 && state->straight_ks == 0 &&
          state->tyt_ep == 0 && state->tyt_ap == 0 && state->tyt_bp == 0 && state->retevis_ap == 0 &&
          state->baofeng_ap == 0 && state->csi_ee == 0 && state->vtx_key_loaded == 0 &&
          state->K1 == 0 && state->R == 0);
}

//48-bit Basic Privacy mask for key number k, as processMbeFrame builds it
static uint64_t bp_mask (int k)
{
  uint64_t kk = BPK[k & 0xFF];
  return ((kk & 0xFF0F) << 32) + (kk << 16) + kk;
}

void web_key_capture (dsd_opts * opts, dsd_state * state, int slot, char * ambe_d)
{
  UNUSED(opts);
  if (!W.inited || !W.auto_key || W.ak_locked || W.ak_found) return;
  if (!no_key_applied (state)) return;      //only genuinely ciphered frames
  if (!slot_is_bp_enc (state, slot)) return;
  W.ak_checked++;

  //bit 48 goes out in the clear, it already has to match the silence frame
  if ((ambe_d[48] & 1) != (int)((AK_SILENCE >> 7) & 1)) return;
  uint64_t c = 0;
  for (int j = 0; j < 48; j++) c = (c << 1) | (uint64_t)(ambe_d[j] & 1);
  uint64_t m = c ^ (AK_SILENCE >> 8); //the mask this frame was ciphered with, if it is silence
  for (int k = 1; k < 256; k++)
  {
    if (bp_mask (k) != m) continue;
    if (k == W.ak_cand) W.ak_hits++;
    else { W.ak_cand = k; W.ak_hits = 1; }
    if (W.ak_hits >= 2) W.ak_found = k; //applied on the next poll
    break;
  }
}

//a key the activity log worked out from an encrypted Motorola packet header (only one key fits)
int web_offer_bp_key (int key)
{
  if (!W.inited || !W.auto_key || key < 1 || key > 255) return 0;
  if (W.ak_locked) return W.state && W.state->K == (unsigned long long)key;
  if (!no_key_applied (W.state)) return 0;
  W.ak_found = key;
  W.ak_pdu = 1;
  return 1;
}

static void run_key_hunt (dsd_opts * opts, dsd_state * state)
{
  if (!W.ak_found || W.ak_locked) return;
  state->K = W.ak_found;
  opts->dmr_mute_encL = 0;
  opts->dmr_mute_encR = 0;
  W.ak_locked = 1;
  if (W.ak_pdu)
    web_log ("Auto-key: found DMR Basic Privacy key %d (from the header of an encrypted data packet).", W.ak_found);
  else
    web_log ("Auto-key: found DMR Basic Privacy key %d (%d ciphered silence frames matched, %lu frames checked).",
             W.ak_found, W.ak_hits, W.ak_checked);
}

//----------------------------------------------------------------------------
// Auto tune: keep the carrier on the tuned channel centred. It sums a second
// of spectra, takes the carrier nearest the tuned frequency within AT_REACH
// and retunes onto its center when that is AT_DEADBAND or more off. Once it
// has a carrier centred it only follows that one (AT_FOLLOW), on AT_HOLD of
// spectra at a time, so it stays put when the channel goes quiet instead of
// moving to another one; the next retune starts it over. The carrier finder is the band scan's,
// with the tuned frequency's DC tone taken off, so a carrier sitting there
// counts like any other.
//
// Previous / Next: tune to the nearest carrier below or above the tuned
// frequency, in PK_MEASURE of spectra summed after the press and within
// their clean part (-15 %..+45 % of the span, as the band scan). Steps
// asked for in a row are made one at a time, each once the spectrum shows
// the last one settled.
//
// Seek (« »): the same search, and with no carrier in view it hops a view
// on (60 % of the span, the views overlapping by SK_OVERLAP) and searches
// there: once a press, or until a carrier turns up with Until found on.
// It stays where it ended when it finds none, or at the tuner's limit.
//----------------------------------------------------------------------------

//add the newest spectrum to s when it is a new one of the tuned frequency, from after the last retune
//settled; returns the seconds of signal summed in s, 0 while there are none
static double spec_sum_add (spec_sum * s, dsd_opts * opts)
{
  W.sf.power = W.sf_power;
  if (spectrum_copy_latest (&W.sf, 16384) && W.sf.bins >= 64 && W.sf.rate && W.sf.seq != s->seq
      && (long long)W.sf.center == (long long)current_freq (opts) && W.sf.start_time >= W.last_tune + BS_SETTLE)
  {
    if (!s->frames || s->bins != W.sf.bins || s->rate != W.sf.rate || s->center != (long long)W.sf.center)
    {
      memset (s->sum, 0, sizeof(float) * W.sf.bins);
      s->frames = 0;
      s->bins = W.sf.bins;
      s->rate = W.sf.rate;
      s->center = (long long)W.sf.center;
      s->t0 = W.sf.start_time;
    }
    for (int i = 0; i < s->bins; i++) s->sum[i] += W.sf.power[i];
    s->frames++;
    s->seq = W.sf.seq;
    s->t1 = W.sf.data_time;
  }
  return s->frames ? s->t1 - s->t0 : 0;
}

//of the carriers found, the one nearest the tuned frequency cur, -1 none
static int nearest_peak (const bs_peak * pk, int n, long long cur)
{
  int best = -1;
  for (int i = 0; i < n; i++)
    if (best < 0 || llabs (pk[i].freq - cur) < llabs (pk[best].freq - cur)) best = i;
  return best;
}

static void run_auto_tune (dsd_opts * opts, dsd_state * state)
{
#ifdef USE_RTLSDR
  if (!W.auto_tune || opts->audio_in_type != 3) return;
  spec_sum * s = &W.at_sum;
  if (opts->p25_trunk || opts->scanner_mode || W.sk_dir) { s->frames = 0; return; } //don't fight trunk/scan tuners or a seek
  if (W.wfm) { s->frames = 0; return; } //a broadcast station's center moves with its audio, and a retune glitches it
  if (spec_sum_add (s, opts) < (W.at_lock ? AT_HOLD : AT_MEASURE)) return;
  long long cur = s->center, reach = W.at_lock ? AT_FOLLOW : AT_REACH;
  bs_peak pk[8];
  int n = bs_find_peaks (s->sum, s->bins, cur, s->rate, cur - reach, cur + reach, PK_THR_DB, s->frames, pk, 8);
  s->frames = 0;
  int best = nearest_peak (pk, n, cur);
  if (best < 0) return; //nothing on the channel (between transmissions, say): stay
  long long off = pk[best].freq - cur;
  if (llabs (off) >= AT_DEADBAND)
  {
    do_tune (opts, state, (long)pk[best].freq);
    web_log ("Auto-tune: centred %+.1f kHz, on %.6f MHz", off / 1000.0, pk[best].freq / 1e6);
  }
  W.at_lock = 1;
#else
  UNUSED2(opts, state);
#endif
}

static void run_peak_step (dsd_opts * opts, dsd_state * state)
{
  if (!W.pk_steps) return;
  if (opts->audio_in_type != 3) { W.pk_steps = 0; return; }
  double now = spectrum_now ();
  spec_sum * s = &W.pk_sum;
  if (spec_sum_add (s, opts) < PK_MEASURE)
  {
    if (now - W.pk_t > PK_WAIT)
    {
      W.pk_steps = 0;
      s->frames = 0;
      cmd_result (W.pk_client, "peak", 0, "No spectrum of the tuned frequency to search.");
    }
    return;
  }
  int up = W.pk_steps > 0;
  W.pk_steps += up ? -1 : 1;
  W.pk_t = now;

  //past the carrier tuned to (PK_GAP); bs_find_peaks keeps to the clean part of the span. Each press
  //sums spectra of its own: older ones could hold a carrier that has gone since
  long long cur = s->center;
  bs_peak pk[BS_MAX_PEAKS];
  int n = bs_find_peaks (s->sum, s->bins, cur, s->rate, up ? cur + PK_GAP : cur - (long long)s->rate,
                         up ? cur + (long long)s->rate : cur - PK_GAP, PK_THR_DB, s->frames, pk, BS_MAX_PEAKS);
  s->frames = 0;
  int best = nearest_peak (pk, n, cur);
  if (best < 0)
  {
    W.pk_steps = 0;
    cmd_result (W.pk_client, "peak", 1, "No signal %s %.6f MHz in view.", up ? "above" : "below", cur / 1e6);
    return;
  }
  retune (opts, state, (long)pk[best].freq); //the press stopped the scans and trunking, and starting one drops the steps
  cmd_result_tuned (W.pk_client, "peak", pk[best].freq, "%s: %.6f MHz, %.0f dB, %.1f kHz wide.",
                    up ? "Next" : "Previous", pk[best].freq / 1e6, pk[best].snr, pk[best].width / 1000.0);
}

static void run_seek (dsd_opts * opts, dsd_state * state)
{
  if (!W.sk_dir) return;
  if (opts->audio_in_type != 3) { W.sk_dir = 0; return; }
  double now = spectrum_now ();
  spec_sum * s = &W.pk_sum;
  if (spec_sum_add (s, opts) < PK_MEASURE)
  {
    if (now - W.pk_t > PK_WAIT)
    {
      W.sk_dir = 0;
      s->frames = 0;
      cmd_result (W.sk_client, "peak", 0, "No spectrum of the tuned frequency to search.");
    }
    return;
  }
  int up = W.sk_dir > 0;
  long long cur = s->center, rate = (long long)s->rate;
  long long top = cur + (long long)(0.45 * rate), bottom = cur - (long long)(0.15 * rate); //the clean part

  //the part of this view not searched yet: past the carrier tuned to, then past the view before
  long long lo = up ? (W.sk_hops ? W.sk_limit - SK_OVERLAP : cur + PK_GAP) : bottom;
  long long hi = up ? top : (W.sk_hops ? W.sk_limit + SK_OVERLAP : cur - PK_GAP);
  bs_peak pk[BS_MAX_PEAKS];
  int n = bs_find_peaks (s->sum, s->bins, cur, s->rate, lo, hi, PK_THR_DB, s->frames, pk, BS_MAX_PEAKS);
  s->frames = 0;
  int best = -1; //the nearest to where the seek began: the lowest going up, the highest going down
  for (int i = 0; i < n; i++)
    if (best < 0 || (up ? pk[i].freq < pk[best].freq : pk[i].freq > pk[best].freq)) best = i;
  if (best >= 0)
  {
    char hops[32] = "";
    if (W.sk_hops) snprintf (hops, sizeof(hops), ", after %d hop%s", W.sk_hops, W.sk_hops == 1 ? "" : "s");
    W.sk_dir = 0;
    retune (opts, state, (long)pk[best].freq);
    cmd_result_tuned (W.sk_client, "peak", pk[best].freq, "Seek %s: %.6f MHz, %.0f dB, %.1f kHz wide%s.", up ? "up" : "down",
                      pk[best].freq / 1e6, pk[best].snr, pk[best].width / 1000.0, hops);
    return;
  }

  //none: it stays here at the end of the tuner's range, and after one hop unless Until found is on
  W.sk_limit = up ? top : bottom;
  if (up ? W.sk_limit >= RTL_FMAX : W.sk_limit <= RTL_FMIN)
  {
    W.sk_dir = 0;
    cmd_result (W.sk_client, "peak", 1, "No signal %s to %.6f MHz, the end of the tuner's range.", up ? "up" : "down",
                W.sk_limit / 1e6);
    return;
  }
  if (W.sk_hops && !W.sk_until)
  {
    W.sk_dir = 0;
    cmd_result (W.sk_client, "peak", 1, "No signal %s to %.6f MHz: press %s again to go on.", up ? "up" : "down",
                W.sk_limit / 1e6, up ? "»" : "«");
    return;
  }

  //a view on, its clean part starting where this one's ended
  long long next = up ? W.sk_limit + (long long)(0.15 * rate) - SK_OVERLAP : W.sk_limit - (long long)(0.45 * rate) + SK_OVERLAP;
  if (up && next + (long long)(0.45 * rate) > RTL_FMAX) next = RTL_FMAX - (long long)(0.45 * rate);
  if (!up && next - (long long)(0.15 * rate) < RTL_FMIN) next = RTL_FMIN + (long long)(0.15 * rate);
  W.sk_hops++;
  W.pk_t = now;
  retune_quiet (opts, state, (long)next);
  char msg[96];
  snprintf (msg, sizeof(msg), "Seeking %s: %.6f MHz… press %s to stop.", up ? "up" : "down", next / 1e6, up ? "»" : "«");
  cmd_reply_tuned (W.sk_client, "peak", 1, next, msg);
}

//----------------------------------------------------------------------------
// Auto decode: switch the decoder to what the sync detector hears
//
// The sync detector (dsd_web_detect.c) listens for every protocol's sync at
// once while the decoder waits on AUTO, which takes P25p1, DMR, YSF, D-STAR and
// X2-TDMA itself. A protocol AUTO doesn't take gets its own decoder, which
// only counts as locked once its sync holds unbroken for a while (hold_ok):
// the short sync words (M17, dPMR, NXDN) false-trigger on noise and analog
// audio. A decoder whose sync doesn't hold in 4 s of signal goes back to AUTO
// and isn't tried again until the next retune.
//
// A CTCSS tone or DCS code, or (with the analog fallback on) 4 s of signal
// with no sync of any protocol heard or held since the last one, calls the
// channel analog FM; the passthrough plays any unsynced signal anyway. The
// verdict lasts until the next retune, but a sync heard later still switches
// the decoder, so a channel shared by analog and digital radios gets both.
//----------------------------------------------------------------------------

static void run_auto_decode (dsd_opts * opts, dsd_state * state)
{
  if (!W.auto_decode) return;
  if (opts->p25_trunk || opts->scanner_mode) return;
  double now = spectrum_now ();

  web_detect_info d;
  web_detect_get (&d);
  if (state->carrier == 1 || d.fam >= 0) W.ad_quiet = d.listen; //something digital: no analog verdict yet

  W.ad_locked = 0;
  if (state->carrier == 1)
  {
    if (W.ad_hold.since == 0) hold_start (&W.ad_hold, now);
    if (hold_ok (opts, &W.ad_hold, now))
    {
      W.ad_locked = 1;
      W.ad_try = -1;
      return;
    }
    if (!hold_stale (&W.ad_hold, now)) return; //not trusted yet, but don't switch away mid-sync either
    //a false chain: the decoder reads most of the audio as frames then, which the detector doesn't
    //get, so listen on AUTO (long syncs only) until the detector hears what is there
    if (W.ad_try < 0 && !mode_is_auto (opts))
    {
      web_log ("Auto-decode: no %s sync that holds, listening on AUTO.", opts->output_name);
      apply_mode (opts, state, "auto");
      return;
    }
  }
  else W.ad_hold.since = 0;

  //a decoder switched to on a find gets 4 s of signal for its sync to hold, then it is AUTO again
  //(the clock limit is for one that holds false syncs, which keep the audio from the detector)
  if (W.ad_try >= 0 && (d.listen - W.ad_try_listen >= 4.0 || now - W.ad_try_t >= 8.0))
  {
    W.ad_reject |= 1u << W.ad_try;
    web_log ("Auto-decode: %s heard, but its sync didn't hold; back to AUTO.", web_detect_name (W.ad_try));
    W.ad_try = -1;
    if (!mode_is_auto (opts)) apply_mode (opts, state, "auto");
    return;
  }
  if (d.fam >= 0 && !(W.ad_reject >> d.fam & 1))
  {
    int r = follow_find (opts, state, &d, "Auto-decode");
    if (r < 0) W.ad_reject |= 1u << d.fam; //told once per channel
    else if (r > 0)
    {
      W.ad_try = d.fam;
      W.ad_try_listen = d.listen;
      W.ad_try_t = now;
      return;
    }
  }

  if (W.ad_analog) return;
  web_analog_info an;
  web_analog_get (&an);
  if (an.tone[0])
  {
    //a CTCSS tone or DCS code says analog FM right away
    W.ad_analog = 1;
    if (W.ad_try < 0 && !mode_is_auto (opts)) apply_mode (opts, state, "auto");
    web_log ("Auto-decode: %s on the channel, treating it as analog FM.", an.tone);
    return;
  }
  if (W.auto_analog && d.listen - W.ad_quiet >= 4.0)
  {
    W.ad_analog = 1;
    web_log ("Auto-decode: no digital sync in 4 s of signal, treating it as analog FM.");
  }
}

//----------------------------------------------------------------------------
// Status snapshot
//----------------------------------------------------------------------------

static const char * burst_label (unsigned int b)
{
  static const char * t[32] = {
    "PI","VLC","TLC","CSBK","MBCH","MBCC","DATA","R12D","R34D","IDLE","R1_D","ERR",
    "DUID ERR","R-S ERR","CRC ERR","NULL","VOICE","","INIT","INIT","PTT","VOICE",
    "HANGTIME","PTT END","IDLE","HDU","VOICE","VOICE","TDU/LC","TSBK","SIGNAL","SIGNAL" };
  if (b < 32) return t[b];
  return "";
}

static void add_slot (jb * b, const char * key, dsd_state * state, int slot, int on)
{
  char enc[64], alias[200];
  web_enc_name (state, slot, enc, sizeof(enc));
  web_talker_alias (state, slot, alias, sizeof(alias));
  jb_obj (b, key);
  jb_str (b, "enc", enc);
  if (slot == 0)
  {
    jb_int (b, "tg", state->lasttg);
    jb_int (b, "src", state->lastsrc);
    jb_str (b, "burst", burst_label (state->dmrburstL));
    int pv = state->lastsynctype == 14 || state->lastsynctype == 15; //ProVoice sends no ALG, provoice.c makes one up
    jb_int (b, "alg", pv ? 0 : state->payload_algid);
    jb_hex (b, "key", (unsigned long long)state->payload_keyid, 4);
    jb_str (b, "call", state->call_string[0]);
    jb_str (b, "gps", web_call_gps (0));
    jb_str (b, "data", state->dmr_lrrp_gps[0]);
    jb_str (b, "alias", alias);
    jb_int (b, "gi", state->gi[0]);
    jb_int (b, "err", state->errs & 0xF);
    jb_int (b, "err2", state->errs2 & 0xF);
    jb_bool (b, "on", on);
  }
  else
  {
    jb_int (b, "tg", state->lasttgR);
    jb_int (b, "src", state->lastsrcR);
    jb_str (b, "burst", burst_label (state->dmrburstR));
    jb_int (b, "alg", state->payload_algidR);
    jb_hex (b, "key", (unsigned long long)state->payload_keyidR, 4);
    jb_str (b, "call", state->call_string[1]);
    jb_str (b, "gps", web_call_gps (1));
    jb_str (b, "data", state->dmr_lrrp_gps[1]);
    jb_str (b, "alias", alias);
    jb_int (b, "gi", state->gi[1]);
    jb_int (b, "err", state->errsR & 0xF);
    jb_int (b, "err2", state->errs2R & 0xF);
    jb_bool (b, "on", on);
  }
  jb_obj_end (b);
}

static void build_status (dsd_opts * opts, dsd_state * state, jb * b)
{
  jb_reset (b);
  jb_obj (b, NULL);
  jb_str (b, "type", "status");
  jb_dbl (b, "t", spectrum_now (), 3);

  //input
  jb_obj (b, "input");
  const char * itype = "pulse";
  if (opts->audio_in_type == 3) itype = "rtl";
  else if (opts->audio_in_type == 8) itype = "tcp";
  else if (opts->audio_in_type == 2) itype = "wav";
  else if (opts->audio_in_type == 4) itype = "bin";
  jb_str (b, "type", itype);
  jb_int (b, "freq", current_freq (opts));
  jb_int (b, "gain", opts->rtl_gain_value);
  jb_int (b, "gain_actual", opts->rtl_gain_actual);
  jb_bool (b, "agc", opts->rtl_gain_value == 0);
  jb_int (b, "gain_manual", W.gain_manual);
  jb_int (b, "ppm", opts->rtlsdr_ppm_error);
  jb_int (b, "vol", opts->rtl_volume_multiplier);
  jb_int (b, "squelch", opts->rtl_squelch_level);
  jb_int (b, "rms", opts->rtl_rms);
  jb_bool (b, "sql_auto", W.sq_auto);
  jb_int (b, "sql_margin", W.sq_margin);
  jb_int (b, "sql_floor", lroundf (W.sq_floor));
  jb_dbl (b, "sql_floor_db", W.sq_floor_db, 1);
  jb_int (b, "sql_chan", lroundf (W.sq_chan));
  jb_int (b, "bw", opts->rtl_bandwidth);
#ifdef USE_RTLSDR
  if (opts->audio_in_type == 3)
  {
    jb_int (b, "rate", rtl_dev_rate ());
    jb_int (b, "rate_target", rtl_dev_rate_target ());
    jb_bool (b, "dagc", opts->rtl_digital_agc);
  }
#endif
  jb_bool (b, "rigctl", opts->use_rigctl);
  jb_int (b, "setmod_bw", opts->setmod_bw);
  jb_obj_end (b);

  //decoder
  jb_obj (b, "decode");
  jb_str (b, "name", opts->output_name);
  jb_bool (b, "carrier", state->carrier);
  jb_str (b, "ftype", state->ftype);
  jb_int (b, "synctype", state->lastsynctype);
  jb_str (b, "sys", (state->lastsynctype >= 0 && state->lastsynctype < 44) ? SyncTypes[state->lastsynctype] : "");
  const char * mod = opts->mod_qpsk ? "QPSK" : (opts->mod_gfsk ? "GFSK" : "C4FM");
  jb_str (b, "mod", mod);
  jb_int (b, "rate", (48000 * opts->wav_interpolator) / (state->samplesPerSymbol ? state->samplesPerSymbol : 10));
  int level = 0;
  if (state->carrier)
  {
    level = (int)(state->max / (opts->mod_qpsk ? 328 : 164));
    if (opts->audio_in_type == 4) level = 50;
    if (level > 100) level = 100;
    if (level < 0) level = 0;
  }
  jb_int (b, "level", level);
  jb_str (b, "mode", mode_key (opts, state));
  jb_bool (b, "analog", spectrum_now () - W.analog_last < 0.6); //analog audio is playing
  jb_bool (b, "monitor", opts->monitor_input_audio);           //analog passthrough armed
  jb_bool (b, "stereo", opts->dmr_stereo);
  jb_int (b, "channels", opts->pulse_digi_out_channels);
  jb_int (b, "digi_rate", opts->pulse_digi_rate_out);
  jb_bool (b, "floating_point", opts->floating_point);
  jb_dbl (b, "digi_gain", state->aout_gain * 2, 0);
  jb_dbl (b, "analog_gain", opts->audio_gainA, 0);
  jb_dbl (b, "audio_gain", opts->audio_gain, 1); //the Digital gain slider: 0 is auto
  jb_obj_end (b);

  //broadcast FM (its Stereo and De-emphasis settings are in the settings message)
  web_wfm_info fm;
  wfm_get (&fm);
  jb_obj (b, "wfm");
  jb_bool (b, "on", fm.running);
  jb_bool (b, "pilot", fm.pilot);
  jb_bool (b, "stereo", fm.stereo);
  jb_int (b, "rate_in", fm.rate_in);
  jb_int (b, "rate_if", fm.rate_if);
  jb_int (b, "level", fm.level);
  jb_obj_end (b);

  //spectrum settings, so every page shows the ones running
  int s_fft, s_fps, s_avg;
  spectrum_get_config (&s_fft, &s_fps, &s_avg);
  jb_obj (b, "spectrum");
  jb_int (b, "fft", s_fft);
  jb_int (b, "fps", s_fps);
  jb_int (b, "avg", s_avg);
  jb_obj_end (b);

  //analog FM identification: what is heard now, and the tone and ANI of the current or last transmission
  web_analog_info an;
  web_analog_get (&an);
  jb_obj (b, "analog_id");
  jb_bool (b, "active", an.active);
  jb_str (b, "tone", an.tone);
  jb_str (b, "tx_tone", an.tx_tone);
  jb_str (b, "ani", an.ani);
  jb_obj_end (b);

  //trunking / scanner
  jb_obj (b, "trunk");
  jb_bool (b, "enabled", opts->p25_trunk);
  jb_bool (b, "scanner", opts->scanner_mode);
  jb_bool (b, "tuned", opts->p25_is_tuned);
  jb_int (b, "cc_freq", state->p25_cc_freq);
  jb_int (b, "vc_freq", state->p25_vc_freq[0]);
  jb_bool (b, "group", opts->trunk_tune_group_calls);
  jb_bool (b, "private", opts->trunk_tune_private_calls);
  jb_bool (b, "data", opts->trunk_tune_data_calls);
  jb_bool (b, "enc", opts->trunk_tune_enc_calls);
  jb_bool (b, "allow_list", opts->trunk_use_allow_list);
  jb_dbl (b, "hangtime", opts->trunk_hangtime, 2);
  jb_int (b, "tg_hold", state->tg_hold);
  //the list's room: the scan list and the control channel hunt share it, and the page fills it from the bookmarks
  const int lcn_max = (int)(sizeof(state->trunk_lcn_freq) / sizeof(state->trunk_lcn_freq[0]));
  jb_int (b, "scan_count", state->lcn_freq_count);
  jb_int (b, "scan_roll", state->lcn_freq_roll);
  jb_int (b, "scan_max", lcn_max);
  jb_bool (b, "can", opts->audio_in_type == 3 || opts->use_rigctl == 1); //a receiver it can retune
  //seconds since the last frame sync: past the hang time the decoder leaves a voice channel, or
  //starts hunting for the control channel
  long long quiet = (long long)(time (NULL) - state->last_cc_sync_time);
  jb_int (b, "quiet", quiet < 0 ? 0 : (quiet > 99999 ? 99999 : quiet));
  jb_arr (b, "hunt");
  for (int i = 0; i < state->lcn_freq_count && i < lcn_max; i++)
    if (state->trunk_lcn_freq[i]) jb_int (b, NULL, state->trunk_lcn_freq[i]);
  jb_arr_end (b);
  web_trunk_json (b);
  jb_obj_end (b);

  //auto features + filters + keys
  jb_obj (b, "flags");
  jb_bool (b, "auto_tune", W.auto_tune);
  jb_bool (b, "seek_until", W.sk_until);
  jb_bool (b, "auto_decode", W.auto_decode);
  jb_bool (b, "lpf", opts->use_lpf);
  jb_bool (b, "hpf", opts->use_hpf);
  jb_bool (b, "pbf", opts->use_pbf);
  jb_bool (b, "hpfd", opts->use_hpf_d);
  jb_bool (b, "payload", opts->payload);
  jb_bool (b, "monitor", W.user_monitor);
  jb_bool (b, "auto_analog", W.auto_analog);
  jb_bool (b, "inverted", opts->inverted_dmr);
  jb_bool (b, "key_loaded", state->keyloader || state->K || state->R || state->A1[0] || state->K1 || state->tyt_ap || state->tyt_ep);
  jb_int (b, "forced_alg", state->forced_alg_id);
  jb_bool (b, "auto_key", W.auto_key);
  jb_bool (b, "rec_wav", opts->dmr_stereo_wav);
  jb_bool (b, "rec_calls", web_rec_enabled ());
  jb_obj_end (b);

  //auto-decode progress, and what the sync detector hears (both it and the band scan use it)
  web_detect_info di;
  web_detect_get (&di);
  jb_obj (b, "auto");
  const char * ad = "off";
  if (W.auto_decode)
  {
    if (opts->p25_trunk || opts->scanner_mode) ad = "paused";
    else if (W.ad_locked && state->carrier) ad = "sync";
    else if (W.ad_try >= 0) ad = "heard";
    else if (W.ad_analog) ad = "analog";
    else if (!channel_active (opts)) ad = "idle";
    else ad = "probe";
  }
  jb_str (b, "state", ad);
  jb_str (b, "heard", W.ad_try >= 0 ? web_detect_name (W.ad_try) : di.name);
  jb_dbl (b, "listen", di.listen, 1);
  jb_obj_end (b);

  //band scan progress
  jb_obj (b, "bscan");
  static const char * bs_names[] = { "off", "sweep", "probe", "found", "fixed" };
  jb_str (b, "state", bs_names[W.bs_state]);
  if (W.bs_state != BS_OFF)
  {
    int probing = W.bs_state != BS_TUNE && W.bs_peak_idx < W.bs_npeaks;
    jb_int (b, "freq", probing ? W.bs_peaks[W.bs_peak_idx].freq : W.bs_win);
    jb_int (b, "win", W.bs_win_idx + 1);
    jb_int (b, "wins", W.bs_win_total);
    jb_int (b, "pass", W.bs_pass);
    jb_int (b, "left", probing ? W.bs_npeaks - W.bs_peak_idx - 1 : 0);
    jb_str (b, "heard", W.bs_state == BS_PROBE && W.bs_find >= 0 ? web_detect_name (W.bs_find) : "");
    jb_dbl (b, "listen", W.bs_state == BS_PROBE ? di.listen : 0, 1);
    jb_str (b, "desc", W.bs_desc);
  }
  int skipping = 0;
  for (int i = 0; i < W.bs_nskip; i++) skipping += spectrum_now () - W.bs_skip_t[i] < BS_SKIP_SECS;
  jb_int (b, "found", W.bs_found);
  jb_int (b, "skipping", skipping);
  jb_int (b, "last_freq", W.bs_last_freq);
  jb_str (b, "last_name", W.bs_last_name);
  jb_bool (b, "skip_known", W.bs_skip_known);
  jb_bool (b, "keep_going", W.bs_keep_going);
  jb_int (b, "excluded", W.bs_nex);
  jb_dbl (b, "threshold", W.bs_thr_db, 0);
  jb_str (b, "msg", W.bs_msg);
  jb_obj_end (b);

  //bookmark scan progress
  jb_obj (b, "bmscan");
  static const char * sc_names[] = { "off", "hop", "listen" };
  jb_str (b, "state", sc_names[W.sc_state]);
  if (W.sc_state != SC_OFF)
  {
    double now = spectrum_now ();
    int pos = 0, n = bm_scan_count (W.sc_bm.freq, W.sc_bm.id, &pos);
    jb_int (b, "id", W.sc_bm.id);
    jb_int (b, "freq", W.sc_bm.freq);
    jb_str (b, "name", W.sc_bm.name);
    jb_str (b, "mode", W.sc_bm.mode[0] ? W.sc_bm.mode : W.sc_mode0);
    jb_int (b, "pos", pos);
    jb_int (b, "n", n);
    jb_bool (b, "held", W.sc_held);
    jb_bool (b, "rest", W.sc_rest);
    jb_int (b, "inview", W.sc_inview);
    jb_bool (b, "skipped", sc_skipped (W.sc_bm.id));
    jb_int (b, "nskip", W.sc_nskip);
    if (W.sc_state == SC_LISTEN)
    {
      //seconds until it moves on, the hang left once it is quiet; -1 while it is active
      int plays = analog_wanted (opts), act = state->carrier == 1 || (sc_open (opts, &an) != 0 && plays);
      double wait = !plays && !W.sc_synced && W.sc_hang < SC_SYNC ? SC_SYNC : W.sc_hang;
      double left = act ? -1 : wait - (now - W.sc_last);
      if (left < 0 && !act) left = 0;
      jb_dbl (b, "on", now - W.sc_open, 1);
      jb_bool (b, "synced", W.sc_synced);
      jb_bool (b, "plays", plays); //its decoder plays analog FM: the open channel counts
      jb_dbl (b, "left", left, 1);
    }
  }
  jb_dbl (b, "hang", W.sc_hang, 1);
  jb_str (b, "msg", W.sc_msg);
  jb_obj_end (b);

  //key-hunt progress
  jb_obj (b, "key_hunt");
  jb_bool (b, "active", W.auto_key);
  jb_bool (b, "locked", W.ak_locked);
  jb_int (b, "checked", (long long)W.ak_checked);
  jb_int (b, "found_key", W.ak_locked ? (int)state->K : 0);
  jb_obj_end (b);

  //per-slot call info
  add_slot (b, "slot1", state, 0, opts->slot1_on);
  add_slot (b, "slot2", state, 1, opts->slot2_on);

  //DMR / P25 / NXDN site context
  jb_obj (b, "site");
  jb_int (b, "dmr_cc", state->dmr_color_code);
  jb_str (b, "dmr_brand", state->dmr_branding);
  jb_str (b, "dmr_brand_sub", state->dmr_branding_sub);
  jb_str (b, "dmr_site", state->dmr_site_parms);
  jb_uint (b, "p2_wacn", state->p2_wacn);
  jb_uint (b, "p2_sysid", state->p2_sysid);
  jb_uint (b, "p2_cc", state->p2_cc);
  jb_uint (b, "p2_rfss", state->p2_rfssid);
  jb_uint (b, "p2_site", state->p2_siteid);
  jb_int (b, "nxdn_ran", (int)state->nxdn_last_ran);
  jb_int (b, "nxdn_tg", state->nxdn_last_tg);
  jb_int (b, "nxdn_rid", state->nxdn_last_rid);
  jb_int (b, "nxdn_cipher", state->nxdn_cipher_type);
  jb_obj_end (b);

  //the decoder's own event history (most recent first, both slots), only while a browser shows it
  jb_arr (b, "events");
  if (web_server_subs () & WEB_SUB_EVENTS)
  {
    const char * empty = "BUMBLEBEETUNA";
    int emitted = 0;
    for (int i = 0; i < 30 && emitted < 24; i++)
    {
      for (int slot = 0; slot < 2 && emitted < 24; slot++)
      {
        Event_History * e = &state->event_history_s[slot].Event_History_Items[i];
        if (strncmp (e->event_string, empty, 13) == 0) continue;
        const char * es = e->event_string;
        while (*es == ' ') es++;
        if (!*es) continue; //the in-progress entry of an idle slot
        jb_obj (b, NULL);
        jb_int (b, "slot", slot + 1);
        jb_str (b, "text", e->event_string);
        if (strncmp (e->text_message, empty, 13) != 0) jb_str (b, "msg", e->text_message);
        if (strncmp (e->alias, empty, 13) != 0) jb_str (b, "alias", e->alias);
        if (strncmp (e->gps_s, empty, 13) != 0) jb_str (b, "gps", e->gps_s);
        if (strncmp (e->internal_str, empty, 13) != 0) jb_str (b, "note", e->internal_str);
        jb_int (b, "color", e->color_pair);
        jb_int (b, "time", (long long)e->event_time);
        jb_obj_end (b);
        emitted++;
      }
    }
  }
  jb_arr_end (b);

  //active trunking channel strings
  jb_arr (b, "channels");
  for (int i = 0; i < 31; i++)
    if (state->active_channel[i][0]) jb_str (b, NULL, state->active_channel[i]);
  jb_arr_end (b);

  jb_obj_end (b);
}

//----------------------------------------------------------------------------
// Public entry points
//----------------------------------------------------------------------------

//Upstream switches the process to the environment's locale (setlocale (LC_ALL, "")) the first time
//it decodes a UTF-16 talker alias (dsd_alias.c, nxdn_element.c), so that %lc prints it. From then on
//printf and strtod take the user's decimal separator, and with a decimal comma (es_AR, most of Europe
//and Latin America) every JSON number with a fraction, "t":1794068886,652, makes the page's JSON.parse
//throw: status and activity stop updating while the console goes on. The decoder thread, which builds
//and parses all of the web's JSON, keeps a locale of its own: the environment's, which %lc wants, with
//C numbers
static void web_c_numbers (void)
{
  locale_t env = newlocale (LC_ALL_MASK, "", (locale_t)0);
  if (env == (locale_t)0) return; //no usable environment locale: upstream's setlocale fails as well, C stays
  locale_t loc = newlocale (LC_NUMERIC_MASK, "C", env);
  if (loc == (locale_t)0) { freelocale (env); return; }
  uselocale (loc); //for the life of the process
}

void web_init (dsd_opts * opts, dsd_state * state)
{
  web_c_numbers (); //web_init runs on the decoder thread
  W.opts = opts;
  W.state = state;
  snprintf (W.password, sizeof(W.password), "%s", opts->web_password);
  W.status_interval = 0.2; //5 Hz status
  W.inited = 1;
  //analog fallback on by default; the passthrough flag is set now so the
  //startup code opens the analog output together with the digital one
  W.auto_analog = 1;
  W.bs_thr_db = 10;
  W.bs_skip_known = 1;
  W.sc_hang = 2;
  W.ad_try = W.bs_find = -1; //no find being tried
  W.cosine_default = opts->frame_m17 ? 1 : opts->use_cosine_filter; //-fz turns it off for M17 only
  W.user_monitor = opts->monitor_input_audio && !mode_is_analog (opts);
  W.gain_manual = opts->rtl_gain_value > 0 ? opts->rtl_gain_value : 0; //0: started on AGC, the page keeps its own
  //Auto floor needs the spectrum (RTL input); a squelch other than the default 100 came from
  //-i rtl:...:sq and is kept
  W.sq_margin = SQ_MARGIN;
  W.sq_auto = opts->audio_in_type == 3 && opts->rtl_squelch_level == 100;
  W.sq_mine = opts->rtl_squelch_level;
  opts->monitor_input_audio = analog_wanted (opts);
  bm_init (opts->web_bookmarks);
  fprintf (stderr, "Web bookmarks: %s\n", bm_path ());
  //the page's settings go next to the bookmarks
  char dir[1024];
  snprintf (dir, sizeof(dir), "%s", bm_path ());
  char * slash = strrchr (dir, '/');
  if (!slash) snprintf (dir, sizeof(dir), ".");
  else slash[slash == dir ? 1 : 0] = 0; //"/x.json" keeps its "/"
  web_settings_init (dir);
  web_act_init (opts, state);
  spectrum_start ();
  //expose the per-call WAV directory for browser download (and nothing else: the working
  //directory can be anyone's home, and without a password downloads need no token)
  web_server_set_area ("wav", opts->wav_out_dir);
  web_log ("DSD-FME web interface ready.");
}

void web_poll (dsd_opts * opts, dsd_state * state)
{
  if (!W.inited) return;

  //drain commands queued by the server thread
  int client;
  char * json;
  int budget = 64;
  while (budget-- > 0 && web_pop_command (&client, &json))
  {
    jv * cmd = jv_parse (json, strlen (json));
    if (cmd)
    {
      apply_command (opts, state, client, cmd);
      jv_free (cmd);
    }
    free (json);
  }

  update_analog (opts, state);
  run_peak_step (opts, state);
  run_seek (opts, state);
  run_auto_tune (opts, state);
  run_auto_decode (opts, state);
  run_band_scan (opts, state);
  run_bm_scan (opts, state);
  run_squelch (opts);
  run_key_hunt (opts, state);
  web_act_poll (opts, state);
  web_rec_poll (opts);
  const char * rec_err = web_rec_error ();
  if (rec_err[0]) web_log ("%s", rec_err);

  //broadcast status at a steady rate when someone is connected
  double now = spectrum_now ();
  if (web_server_clients () > 0 && now - W.last_status >= W.status_interval)
  {
    static jb b;
    build_status (opts, state, &b);
    web_broadcast (WEB_KIND_STATUS, WS_OP_TEXT, b.buf, b.len, 0);
    W.last_status = now;
  }
}

void web_shutdown (dsd_opts * opts, dsd_state * state)
{
  UNUSED2(opts, state);
  if (!W.inited) return;
  wfm_stop (); //reads the spectrum's ring
  spectrum_stop ();
  web_server_stop ();
  web_rec_shutdown ();
  W.inited = 0;
}

//analog audio went out lately (the monitor is playing what is on the channel)
int web_analog_playing (void)
{
  return W.inited && spectrum_now () - W.analog_last < 0.6;
}

//8 kHz decoded voice (or 48 kHz analog) tap -> web audio subscribers
void web_audio_push (dsd_opts * opts, const void * data, size_t nbytes, int analog)
{
  if (!W.inited || nbytes == 0) return;
  if (W.wfm) return; //the broadcast FM thread sends the audio (dsd_web_wfm.c)
  if (analog) W.analog_last = spectrum_now ();
  //calls are recorded as they play here, with or without a browser listening
  web_rec_audio (data, nbytes, analog ? 1 : opts->pulse_digi_out_channels, analog ? 0 : opts->floating_point,
                 analog ? 48000 : opts->pulse_digi_rate_out, analog);
  if (!(web_server_subs () & WEB_SUB_AUDIO)) return;

  uint8_t hdr[8];
  hdr[0] = WEB_BIN_AUDIO;
  hdr[1] = analog ? 1 : (uint8_t)opts->pulse_digi_out_channels; //channels
  hdr[2] = analog ? 0 : (uint8_t)(opts->floating_point ? 1 : 0); //0 int16, 1 float32
  uint16_t rate_div = analog ? 480 : (uint16_t)(opts->pulse_digi_rate_out / 100); //rate/100
  hdr[3] = (uint8_t)(rate_div & 0xFF);
  hdr[4] = (uint8_t)((rate_div >> 8) & 0xFF);
  hdr[5] = 0; hdr[6] = 0; hdr[7] = 0;

  uint8_t * msg = malloc (8 + nbytes);
  if (!msg) return;
  memcpy (msg, hdr, 8);
  memcpy (msg + 8, data, nbytes);
  web_broadcast (WEB_KIND_AUDIO, WS_OP_BINARY, msg, 8 + nbytes, WEB_SUB_AUDIO);
  free (msg);
}

//called as getFrameSync starts: carrier still set means the previous frame was accepted
void web_frame_tap (dsd_state * state)
{
  if (W.inited && state->carrier == 1) W.frames++;
}

//frames counted so far: the sync detector's audio has a gap where they were read
unsigned long web_frames_accepted (void)
{
  return W.frames;
}

//a decoder found a frame whose FEC checked out (M17 LICH)
void web_frame_good (void)
{
  if (W.inited) W.good++;
}

void web_event_pushed (Event_History_I * event_struct)
{
  UNUSED(event_struct);
  //status push carries events; nothing extra needed here
}

void web_symbol_tap (int symbol)
{
  UNUSED(symbol);
}
