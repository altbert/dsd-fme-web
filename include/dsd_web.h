/*-------------------------------------------------------------------------------
 * dsd_web.h
 * DSD-FME Web Interface (HTTP/WebSocket server, spectrum, scanner, auto tune)
 *
 * The web interface runs an embedded HTTP/WebSocket server thread. All decoder
 * state is only touched on the main (decoder) thread inside web_poll, the
 * server thread only moves bytes between sockets and queues.
 *-----------------------------------------------------------------------------*/

#ifndef DSD_WEB_H
#define DSD_WEB_H

#include "dsd.h"

#ifdef __cplusplus
extern "C" {
#endif

//per client queue policy kinds
#define WEB_KIND_CTRL    0
#define WEB_KIND_STATUS  1
#define WEB_KIND_FFT     2
#define WEB_KIND_AUDIO   3
#define WEB_KIND_CONSOLE 4

//client subscription bits
#define WEB_SUB_FFT      0x01
#define WEB_SUB_AUDIO    0x02
#define WEB_SUB_CONSOLE  0x04
#define WEB_SUB_EVENTS   0x08 //the decoder's own event history in the status snapshots

//first byte of binary websocket frames
#define WEB_BIN_FFT      0x01
#define WEB_BIN_AUDIO    0x02
#define WEB_BIN_CONSOLE  0x03

//websocket opcodes
#define WS_OP_TEXT       0x1
#define WS_OP_BINARY     0x2

//----------------------------------------------------------------------------
// JSON parser and builder (dsd_web_json.c)
//----------------------------------------------------------------------------

typedef enum { JV_NULL = 0, JV_BOOL, JV_NUM, JV_STR, JV_ARR, JV_OBJ } jv_type;

typedef struct jv
{
  jv_type t;
  int b;
  double num;
  char * str;         //string value (JV_STR) or raw number text (JV_NUM)
  char * key;         //member name when inside an object
  struct jv * child;  //first element/member
  struct jv * next;   //next sibling
} jv;

jv * jv_parse (const char * s, size_t len);
void jv_free (jv * v);
jv * jv_get (jv * obj, const char * key);
jv * jv_at (jv * arr, int index);
jv * jv_first (jv * arr); //first element, iterate with ->next
int jv_count (jv * arr);
const char * jv_str (jv * obj, const char * key, const char * def);
double jv_num (jv * obj, const char * key, double def);
long long jv_int (jv * obj, const char * key, long long def);
int jv_bool (jv * obj, const char * key, int def);
int jv_has (jv * obj, const char * key);

typedef struct
{
  char * buf;
  size_t len;
  size_t cap;
  int depth;
  uint8_t first[32]; //first element flag per nesting level
} jb;

void jb_init (jb * b);
void jb_free (jb * b);
void jb_reset (jb * b);
void jb_raw (jb * b, const char * s);
void jb_rawn (jb * b, const char * s, size_t n);
void jb_printf (jb * b, const char * fmt, ...);
void jb_obj (jb * b, const char * key);   //begin object (key may be NULL)
void jb_obj_end (jb * b);
void jb_arr (jb * b, const char * key);   //begin array (key may be NULL)
void jb_arr_end (jb * b);
void jb_key (jb * b, const char * key);
void jb_str (jb * b, const char * key, const char * s);
void jb_strn (jb * b, const char * key, const char * s, size_t n);
void jb_int (jb * b, const char * key, long long v);
void jb_uint (jb * b, const char * key, unsigned long long v);
void jb_dbl (jb * b, const char * key, double v, int prec);
void jb_bool (jb * b, const char * key, int v);
void jb_null (jb * b, const char * key);
void jb_hex (jb * b, const char * key, unsigned long long v, int width); //hex as string
void jb_escape (jb * b, const char * s, size_t n); //append escaped string body (valid UTF-8 output)

//----------------------------------------------------------------------------
// Server (dsd_web_server.c)
//----------------------------------------------------------------------------

//embedded static files (generated at build time from the web/ directory)
typedef struct
{
  const char * path;
  const char * mime;
  const unsigned char * data;
  unsigned int len;
} web_asset;

extern const web_asset web_assets[];
extern const unsigned int web_assets_count;

int  web_server_start (const char * bind_addr, int port, const char * root_dir, const char * data_dir, const char * password);
void web_server_set_area (const char * name, const char * path); //download area name -> directory
void web_server_stop (void);
int  web_server_clients (void);
uint32_t web_server_subs (void); //union of all client subscriptions
void web_broadcast (int kind, int opcode, const void * data, size_t len, uint32_t need_sub);
void web_send (int client_id, int kind, int opcode, const void * data, size_t len);
int  web_pop_command (int * client_id, char ** json);
void web_set_subs (int client_id, uint32_t subs);
int  web_client_authed (int client_id);
void web_set_authed (int client_id, int authed);
const char * web_session_token (void);
int  web_path_component_ok (const char * s);

//----------------------------------------------------------------------------
// Spectrum (dsd_spectrum.c)
//----------------------------------------------------------------------------

typedef struct
{
  int bins;              //number of bins in power[]
  uint64_t center;       //hardware center frequency (Hz) of the frame
  uint32_t rate;         //sample rate (span) in Hz
  uint64_t seq;          //frame sequence number
  double data_time;      //wall time (s) when the newest sample in the frame arrived
  double start_time;     //and when its oldest one did (a frame can reach back a second or more)
  double bin_unit;       //power a bin shows for white IQ noise of variance 1 (I² + Q², 8-bit steps)
  int avg;               //FFTs averaged into the frame
  float * power;         //linear power per bin, low to high frequency
} spectrum_frame;

void spectrum_start (void);
void spectrum_stop (void);
void spectrum_push_iq (const int16_t * iq, int n, uint32_t center, uint32_t rate, int rotated); //from RTL demod thread
void spectrum_configure (int fft_size, int fps, int averaging);
void spectrum_get_config (int * fft_size, int * fps, int * averaging);
int  spectrum_copy_latest (spectrum_frame * out, int max_bins); //returns 1 if a frame was copied
double spectrum_dc_power (int k); //power the IQ conversion's DC tone puts k bins from the tuned frequency
double spectrum_now (void);
int  spectrum_read_iq (uint64_t * pos, uint64_t * mark, int16_t * out, int max, uint32_t * rate, int * restart); //IQ for another reader

//----------------------------------------------------------------------------
// Broadcast FM (dsd_web_wfm.c): demodulates the spectrum's IQ on a thread of its own
//----------------------------------------------------------------------------

typedef struct
{
  int running;         //the demodulator runs (the decoder is set to "wfm")
  int stereo;          //the 19 kHz pilot is locked and stereo is on: L and R are decoded
  int pilot;           //the pilot is locked (with Stereo off too)
  int want_stereo;     //Stereo setting
  int deemph;          //de-emphasis in microseconds, 0 = off
  int rate_in;         //IQ rate it reads (Hz), 0 none yet
  int rate_if;         //rate it demodulates at
  int level;           //peak audio level, % of full scale (decays over 0.3 s)
  double pilot_pct;    //the pilot's share of the full deviation, % (while it is locked)
} web_wfm_info;

void wfm_start (void);                   //decoder thread
void wfm_stop (void);
int  wfm_running (void);
void wfm_configure (int stereo, int deemph_us); //any thread; the running demodulator takes it at once
void wfm_get (web_wfm_info * out);
void wfm_system_json (jb * b);           //the "fm" part of the system picture, nothing when it isn't running

//RDS (dsd_web_rds.c): decoded from broadcast FM's multiplex on its thread
typedef struct rds_dec rds_dec;
typedef struct
{
  int sync;            //in step with the station's RDS blocks
  int good;            //% of the last 50 blocks that checked out (with 1 or 2 bit bursts corrected)
  unsigned long groups;//groups decoded since the retune
  int pi;              //programme identification, -1 none yet
  int pty, tp, ta, ms; //programme type, traffic programme, traffic announcement, 1 music 0 speech; -1 not heard
  int ecc;             //extended country code, -1 none
  char ps[200];        //station name, UTF-8: the PS, or the text it scrolls through; "" until a whole page came
  char ps_text[260];   //while the PS pages change: the text scrolled or paged through since the last break
  char rt[260];        //radio text, "" until a whole one came
  char ptyn[40];       //programme type name
  char ct[48];         //clock time the station sent, local, "" none
  int naf;
  long af[25];         //alternative frequencies (Hz), ascending
} web_rds_info;

rds_dec * rds_new (double fs, int max_n); //multiplex at fs (Hz), handed over max_n samples at a time at most
void rds_free (rds_dec * r);
void rds_reset (rds_dec * r);            //a retune: start over and forget the station
void rds_mpx (rds_dec * r, const float * m, int n);
void rds_get (web_rds_info * out);       //any thread
void rds_clear (void);                   //broadcast FM stopped

//----------------------------------------------------------------------------
// Bookmarks (dsd_web_bookmarks.c), decoder thread only
//----------------------------------------------------------------------------

#define WEB_BM_MAX 1000

typedef struct
{
  int id;
  long long freq;  //Hz
  char name[96];
  char group[48];
  char mode[16];   //decoder key (see web_mode_valid), "" keeps the current decoder
  char mod[8];     //"c4fm" / "qpsk" / "gfsk", "" keeps the current modulation
  int scan;        //selected for the bookmark scan
} web_bookmark;

void bm_init (const char * path); //load the list, NULL or "" = default location
const char * bm_path (void);
int  bm_get (int id, web_bookmark * out);
int  bm_near (long long freq, long long tol); //id of the closest bookmark within tol Hz, 0 = none
int  bm_add (const web_bookmark * bm);       //add (no duplicate per channel), returns the id
int  bm_scan_next (long long freq, int id, web_bookmark * out); //next selected bookmark after (freq, id), wrapping; 0 = none
int  bm_scan_count (long long freq, int id, int * pos);         //selected bookmarks, and the place of (freq, id) among them
void bm_send (int client); //client < 0 sends to everybody
int  bm_command (int client, const char * cmd, jv * j); //returns 1 if cmd was a bookmark command

//----------------------------------------------------------------------------
// Settings the page keeps on the host (dsd_web_settings.c), decoder thread only
//----------------------------------------------------------------------------

void web_settings_init (const char * dir);                      //load <dir>/web_settings.json
int  web_settings_command (int client, const char * cmd, jv * j); //returns 1 if cmd was a settings command

//----------------------------------------------------------------------------
// Activity log and system picture (dsd_web_data.c), decoder thread only
//----------------------------------------------------------------------------

#define GROUP_ARRAY_MAX 0xFFFF //entries dsd_main allocates for state->group_array (nothing checks its writes)

void web_act_init (dsd_opts * opts, dsd_state * state);
void web_act_poll (dsd_opts * opts, dsd_state * state); //track calls, broadcast new items
void web_act_send (int client);                         //everything kept, for a browser that just connected
void web_act_clear (void);
void web_act_retuned (void);                            //new frequency: forget the P25 site picture
void web_enc_name (dsd_state * state, int slot, char * out, size_t n); //encryption on a slot's call, "" if clear
void web_talker_alias (dsd_state * state, int slot, char * out, size_t n); //talker alias of a slot's call, "" if none
const char * web_call_gps (int slot); //GPS sent during the slot's current call, "" if none
int  web_offer_bp_key (int key); //a Basic Privacy key found in packet data; 1 if Auto-find took it (dsd_web.c)
void web_trunk_json (jb * b);    //inside the status "trunk" object: the followed call, the last one, tallies, skips
int  web_trunk_skip (dsd_opts * opts, dsd_state * state); //block the followed call until it ends (the caller returns to the CC)
void web_tg_mode (long long id, const char * mode);       //"A" follow / "B" don't follow a talkgroup or radio
void web_tg_name (long long id, const char * name);
void web_groups_reset (void);                    //a group CSV import replaced state->group_array
void web_bandplan_reset (void);                  //a P25 bandplan was imported or dropped
int  web_p25_cc_list (long long * out, int max); //the site's control channel, then its secondary ones

//----------------------------------------------------------------------------
// Call recordings (dsd_web_rec.c), decoder thread only
//----------------------------------------------------------------------------

//an ended call, for its recording's details and for matching upstream's per-call WAV files
typedef struct
{
  uint32_t id;               //activity item id
  double t, t_end;           //wall clock
  long long src, dst;        //-1 = none
  const char * srcs, * dsts; //callsign style ids
  const char * proto;
  const char * json;         //the activity item as rendered
} web_rec_call;

//channels: 0 = TS1 or the only one, 1 = TS2, 2 = analog
double web_rec_open (int ch, uint32_t id);  //0 recording, -1 not (off, or no folder)
double web_rec_close (int ch, uint32_t id); //seconds of audio kept, 0 none
void web_rec_ended (const web_rec_call * call);
void web_rec_audio (const void * data, size_t nbytes, int channels, int is_float, int rate, int analog);
void web_rec_set (int on);
int  web_rec_enabled (void);
void web_rec_poll (dsd_opts * opts);        //matches new per-call WAV files to their calls
int  web_rec_keep (dsd_opts * opts, uint32_t id, char * out, size_t n); //0 and the name, -1 and why
int  web_rec_delete (dsd_opts * opts, const char * area, const char * name);
void web_rec_list (dsd_opts * opts, jb * b);
const char * web_rec_error (void);          //a problem met while recording, "" none
void web_rec_shutdown (void);

//----------------------------------------------------------------------------
// Analog FM identification (dsd_web_analog.c), decoder thread
//----------------------------------------------------------------------------

typedef struct
{
  int active;          //the channel is open (over the squelch) now
  char tone[16];       //"CTCSS 100.0" / "DCS 023N" while it is heard, "" otherwise
  char tx_tone[16];    //the tone of the current or last transmission
  char ani[24];        //the DTMF ANI of the current or last transmission
  unsigned long tx;    //transmissions so far (key-ups)
  double t_keyup;      //wall clock of the last key-up
  int voice;           //this transmission sounds like speech so far (not noise, not a digital signal)
} web_analog_info;

void web_analog_retuned (dsd_opts * opts); //tuned to opts->rtlsdr_center_freq: forget the last channel (the tap, web_analog_tap, is in dsd.h)
double web_retune_settle (dsd_opts * opts); //seconds the old channel's audio keeps coming after a retune
void web_analog_get (web_analog_info * out);
int  web_analog_playing (void); //analog audio went out in the last 0.6 s (dsd_web.c)

//----------------------------------------------------------------------------
// Every protocol's frame sync at once (dsd_web_detect.c), decoder thread
//----------------------------------------------------------------------------

typedef struct
{
  int fam;             //protocol heard now (its last sync within 1.5 s of audio), -1 none
  char key[12];        //decoder it goes to: "nxdn48", "nxdn96", "dpmr", "m17", "provoice", "p25p2", or "auto"
  char name[12];       //"NXDN48", "DMR"...
  int inverted;        //heard inverted (told apart for the protocols that have upright and inverted syncs)
  int syncs;           //its syncs since the reset
  double listen;       //seconds of open-channel audio examined since the reset
} web_detect_info;

void web_detect_audio (dsd_opts * opts, dsd_state * state, const short * in, int n, int settling); //web_analog_tap's audio
void web_detect_reset (void); //a new channel: forget what was heard
void web_detect_get (web_detect_info * out);
const char * web_detect_name (int fam);
int  web_detect_covered (dsd_opts * opts, dsd_state * state, int fam); //the decoder as set syncs on it
int  web_detect_polarity_ok (dsd_opts * opts, const web_detect_info * d); //...with the Inverted setting as it is
unsigned long web_frames_accepted (void); //decoder frames counted by web_frame_tap (dsd_web.c)

//----------------------------------------------------------------------------
// Main thread interface (dsd_web.c)
//----------------------------------------------------------------------------

int  web_mode_valid (const char * key); //decoder keys accepted by the "mode" command and bookmarks
void web_init (dsd_opts * opts, dsd_state * state);
void web_poll (dsd_opts * opts, dsd_state * state);
void web_shutdown (dsd_opts * opts, dsd_state * state);
void web_audio_push (dsd_opts * opts, const void * data, size_t nbytes, int analog);
void web_event_pushed (Event_History_I * event_struct);
void web_symbol_tap (int symbol);

#ifdef __cplusplus
}
#endif

#endif //DSD_WEB_H
