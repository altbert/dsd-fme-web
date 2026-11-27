/*-------------------------------------------------------------------------------
 * dsd_web_rds.c
 * DSD-FME Web Interface: RDS, the data a broadcast FM station sends at 57 kHz
 *
 * The broadcast FM demodulator (dsd_web_wfm.c) hands over its multiplex at the
 * IF rate. RDS rides on it as a suppressed 57 kHz subcarrier, BPSK, 1187.5
 * bit/s, each bit differentially coded and then biphase coded (two symbols of
 * opposite sign, 2375 a second):
 *
 *   multiplex -> mixed down from 57 kHz -> low pass (2.6 kHz: the top of L-R is
 *   4 kHz away) and decimated to about 19 kHz -> root raised cosine matched
 *   filter (roll-off 1, as the standard shapes it) -> symbol timing (Gardner)
 *   -> carrier phase (a Costas loop) -> biphase pairs -> differential decoding
 *   -> 26-bit blocks, found by their checkwords (offset words A, B, C, C', D);
 *   in sync, bursts of 1 or 2 bit errors are corrected -> groups
 *
 * From the groups: the station's name (PS), radio text, programme type and its
 * name, PI code, extended country code, traffic flags, music / speech, the
 * clock time and the alternative frequencies. What is decoded is published
 * under a lock for the page (rds_get); the rest runs on the broadcast FM thread.
 *
 * The 8 characters of the PS are meant for the name, but many stations page or
 * scroll longer text through them. A page only counts once its four segments
 * came in order, and the pages are chained into a stream, joined where one is
 * the last scrolled on by 1 to 4 characters; the name is a page that stays, or
 * the text the stream repeats, and the text being scrolled shows too.
 *
 * The character table (G0, EN 50067 Annex E) is redsea's (src/text/rdsstring.cc),
 * whose source files carry this notice:
 *
 *   Copyright (c) Oona Räisänen
 *
 *   Permission to use, copy, modify, and/or distribute this software for any
 *   purpose with or without fee is hereby granted, provided that the above
 *   copyright notice and this permission notice appear in all copies.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *   WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *   MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *   ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *   WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *   ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *   OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *-----------------------------------------------------------------------------*/

#include "dsd_web.h"
#include <pthread.h>

#define RDS_F     57000.0
#define RDS_SYM   2375.0   //biphase symbols a second, two a bit
#define RDS_PASS  2600.0   //the RDS band is 57 kHz +- 2.4 kHz...
#define RDS_STOP  4200.0   //...and the top of L-R reaches 53 kHz
#define RDS_ATT   50.0
#define RDS_FS    19000.0  //decimated to no less than this: 8 samples a symbol
#define RRC_SPAN  4        //matched filter: symbols each side
#define RING      32       //matched filter outputs kept for the timing interpolation (a power of 2)
#define PS_STREAM 256      //PS pages kept one after another, to find what they scroll or page through
#define PS_HELD   4        //a PS page that comes this many times in a row is the name
#define PS_BREAK  0x01     //in the stream: two pages that don't join
#define PS_CAND   6        //texts that proved to be a name (held, or repeated), with their votes
#define T_GAIN    0.01     //timing loop: share of a symbol the normalized error moves the strobe
#define LOST_BAD  42       //sync is dropped with more bad blocks than this in the last 50 (redsea's limit)...
#define LOST_RUN  10       //...or this many in a row (the station faded, or the frequency changed)
#define FEC_BAD   20       //errors are corrected only while fewer of the last 50 blocks were bad: on a
                           //worse signal 1 in 20 random blocks would pass as corrected

//offset words of blocks A, B, C, C' and D; a good block's checkword syndrome is its offset word
enum { OFS_A, OFS_B, OFS_C, OFS_CP, OFS_D };
static const uint16_t OFFSET[5] = { 0x0FC, 0x198, 0x168, 0x350, 0x1B4 };

//RDS basic character set (G0) to UTF-8; control codes are spaces, 0x0D ends a radio text (handled before)
static const char * const G0[256] = {
  " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ",
  " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", " ", "\xC2\xAD",
  " ", "!", "\"","#", "¤", "%", "&", "'", "(", ")", "*", "+", ",", "-", ".", "/",
  "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ":", ";", "<", "=", ">", "?",
  "@", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O",
  "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "[", "\\","]", "―", "_",
  "‖", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o",
  "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "{", "|", "}", "¯", " ",
  "á", "à", "é", "è", "í", "ì", "ó", "ò", "ú", "ù", "Ñ", "Ç", "Ş", "β", "¡", "Ĳ",
  "â", "ä", "ê", "ë", "î", "ï", "ô", "ö", "û", "ü", "ñ", "ç", "ş", "ǧ", "ı", "ĳ",
  "ª", "α", "©", "‰", "Ǧ", "ě", "ň", "ő", "π", "€", "£", "$", "←", "↑", "→", "↓",
  "º", "¹", "²", "³", "±", "İ", "ń", "ű", "µ", "¿", "÷", "°", "¼", "½", "¾", "§",
  "Á", "À", "É", "È", "Í", "Ì", "Ó", "Ò", "Ú", "Ù", "Ř", "Č", "Š", "Ž", "Ð", "Ŀ",
  "Â", "Ä", "Ê", "Ë", "Î", "Ï", "Ô", "Ö", "Û", "Ü", "ř", "č", "š", "ž", "đ", "ŀ",
  "Ã", "Å", "Æ", "Œ", "ŷ", "Ý", "Õ", "Ø", "Þ", "Ŋ", "Ŕ", "Ć", "Ś", "Ź", "Ŧ", "ð",
  "ã", "å", "æ", "œ", "ŵ", "ý", "õ", "ø", "þ", "ŋ", "ŕ", "ć", "ś", "ź", "ŧ", " " };

struct rds_dec
{
  double fs;                 //multiplex rate
  float wr, wi, mr, mi;      //57 kHz mixer: its step and the rotator
  int mn;                    //samples since the rotator was renormalized
  int dec, nt;               //low pass: decimation, taps...
  float * h, * bi, * bq;     //...the taps and its input (history and new samples)
  int blen, bpos;
  double fsr, sps;           //rate after it, and samples a symbol there
  int nm;                    //matched filter: taps...
  float * hm, * xi, * xq;    //...and its input
  int xlen, xpos;
  float ri[RING], rq[RING];  //matched filter outputs, by index
  uint64_t k;                //outputs so far
  double tn;                 //the next symbol strobe, in outputs
  float si0, sq0;            //the last strobe
  float pw;                  //symbol power
  double cph, cfr, ca, cb;   //carrier phase loop
  float u0;                  //the last symbol, carrier removed
  float acc[2];              //how far apart the two symbols of a pair are, by pairing
  unsigned long nsym;
  int pair;                  //the pairing taken: the parity of a bit's second symbol
  int raw0;                  //the last bit before differential decoding
  uint32_t reg;              //the last 26 bits
  unsigned long nbits;
  int sync, idx, bitc;       //block sync: the block expected next (0 A .. 3 D), bits into it
  int fresh;                 //blocks a new sync still has to show without errors before it is trusted
  int run;                   //bad blocks in a row
  int h_idx;                 //hunting: the last block found, -1 none...
  unsigned long h_pos;       //...and the bit it ended on
  uint16_t blk[4];
  int ok[4];                 //0 bad, 1 as sent, 2 corrected
  uint64_t hist;             //bad blocks among the last 50 (a bit each)
  int nhist;
  uint16_t corr_syn[51];     //syndromes of the 1 and 2 bit bursts, and the bursts
  uint32_t corr_pat[51];

  //what the groups told
  int pi_cand, pi_n, pi, pty, tp, ta, ms, ecc;
  int pty_cand, tp_cand;     //programme type and traffic flag as last heard: taken when heard twice
  uint8_t ps[8], rt[64], ptyn[8];
  int ps_mask, ptyn_mask, ptyn_ab, rt_ab, rt_b;
  int ps_loose;              //the station sends its PS segments out of order: whole sets count
  int ps_since;              //PS segments since the last whole page
  uint8_t page[8];           //the last whole PS page...
  int page_n;                //...and how many times in a row it came, 0 none yet
  uint8_t stream[PS_STREAM]; //the pages one after another (PS_BREAK where they don't join)
  int slen;
  struct { uint8_t t[64]; int n; unsigned votes; } cand[PS_CAND]; //the name: the text with the most votes
  uint32_t rt_mask;          //2-character units received
  char rt_done[260];         //the last whole radio text
  char ct[48];
  long af[25];
  int naf;
  unsigned long groups;
};

static pthread_mutex_t pmtx = PTHREAD_MUTEX_INITIALIZER;
static web_rds_info P = { .pi = -1, .pty = -1, .tp = -1, .ta = -1, .ms = -1, .ecc = -1 };

//--- Small helpers ----------------------------------------------------------

typedef float v4sf __attribute__ ((vector_size (16)));
static inline v4sf v4_load (const float * p) { v4sf v; memcpy (&v, p, sizeof(v)); return v; }
static inline float dot (const float * h, const float * x, int n) //n a multiple of 4
{
  v4sf a = { 0, 0, 0, 0 };
  for (int i = 0; i < n; i += 4) a += v4_load (h + i) * v4_load (x + i);
  return a[0] + a[1] + a[2] + a[3];
}

static double bessel_i0 (double x)
{
  double s = 1, t = 1;
  for (int k = 1; k < 60; k++)
  {
    t *= (x / (2 * k)) * (x / (2 * k));
    s += t;
    if (t < 1e-12 * s) break;
  }
  return s;
}

//remainder of a 26-bit block by the generator x^10 + x^8 + x^7 + x^5 + x^4 + x^3 + 1
static uint32_t syndrome (uint32_t r)
{
  for (int i = 25; i >= 10; i--)
    if (r >> i & 1) r ^= 0x5B9u << (i - 10);
  return r & 0x3FF;
}

//G0 text to UTF-8, without the spaces at the ends; a radio text ends at 0x0D
static void text_utf8 (const uint8_t * s, int n, char * out, size_t cap)
{
  size_t o = 0;
  for (int i = 0; i < n && s[i] != 0x0D; i++)
  {
    const char * u = G0[s[i]];
    size_t l = strlen (u);
    if (o + l >= cap) break;
    memcpy (out + o, u, l);
    o += l;
  }
  while (o > 0 && out[o - 1] == ' ') o--;
  out[o] = 0;
  size_t lead = 0;
  while (out[lead] == ' ') lead++;
  if (lead) memmove (out, out + lead, o - lead + 1);
}

//--- Groups -----------------------------------------------------------------

static void forget_station (rds_dec * r)
{
  r->pi_cand = r->pi = r->pty = r->tp = r->ta = r->ms = r->ecc = r->pty_cand = r->tp_cand = -1;
  r->pi_n = 0;
  memset (r->ps, ' ', sizeof(r->ps));
  memset (r->rt, ' ', sizeof(r->rt));
  memset (r->ptyn, ' ', sizeof(r->ptyn));
  r->ps_mask = r->ptyn_mask = 0;
  r->ps_loose = r->ps_since = r->page_n = r->slen = 0;
  memset (r->cand, 0, sizeof(r->cand));
  r->ptyn_ab = r->rt_ab = r->rt_b = -1;
  r->rt_mask = 0;
  r->rt_done[0] = r->ct[0] = 0;
  r->naf = 0;
  r->groups = 0;
}

static void af_code (rds_dec * r, int code)
{
  if (code < 1 || code > 204) return; //205 filler, 224-249 how many follow, 250 an LF/MF one follows
  long f = 87500000L + code * 100000L;
  int i = 0;
  while (i < r->naf && r->af[i] < f) i++;
  if (i < r->naf && r->af[i] == f) return;
  if (r->naf >= 25) return;
  memmove (r->af + i + 1, r->af + i, sizeof(long) * (r->naf - i));
  r->af[i] = f;
  r->naf++;
}

//4A: modified Julian day and UTC, with the local offset in half hours (date as EN 50067 Annex G)
static void clock_time (rds_dec * r, const uint16_t * b)
{
  long mjd = ((long)(b[1] & 3) << 15) | (b[2] >> 1);
  int hour = ((b[2] & 1) << 4) | (b[3] >> 12), minute = (b[3] >> 6) & 63;
  int neg = (b[3] >> 5) & 1, off = b[3] & 31;
  if (hour > 23 || minute > 59 || off > 28) return;
  long t = hour * 60 + minute + (neg ? -off : off) * 30, day = mjd;
  while (t < 0) { t += 1440; day--; }
  while (t >= 1440) { t -= 1440; day++; }
  int yp = (int)((day - 15078.2) / 365.25);
  int mp = (int)((day - 14956.1 - (int)(yp * 365.25)) / 30.6001);
  int dd = (int)(day - 14956 - (int)(yp * 365.25) - (int)(mp * 30.6001));
  int k = mp == 14 || mp == 15;
  int y = yp + k + 1900, mo = mp - 1 - k * 12;
  if (y < 2000 || y > 2099 || mo < 1 || mo > 12 || dd < 1 || dd > 31) return;
  char zone[16] = "UTC";
  if (off) snprintf (zone, sizeof(zone), "UTC%c%d%s", neg ? '-' : '+', off / 2, off & 1 ? ":30" : "");
  snprintf (r->ct, sizeof(r->ct), "%04d-%02d-%02d %02ld:%02ld (%s)", y, mo, dd, t / 60, t % 60, zone);
}

//G0 bytes to UTF-8, spaces at the ends and doubled ones left out, PS_BREAK as a space
static void bytes_utf8 (const uint8_t * s, int n, char * out, size_t cap)
{
  uint8_t t[PS_STREAM];
  int m = 0;
  for (int i = 0; i < n && m < PS_STREAM; i++)
  {
    uint8_t c = s[i] == PS_BREAK ? ' ' : s[i];
    if (c == ' ' && (m == 0 || t[m - 1] == ' ')) continue;
    t[m++] = c;
  }
  text_utf8 (t, m, out, cap);
}

static void stream_add (rds_dec * r, const uint8_t * s, int n)
{
  if (r->slen + n > PS_STREAM)
  {
    int drop = r->slen + n - PS_STREAM / 2;
    if (drop > r->slen) drop = r->slen;
    memmove (r->stream, r->stream + drop, r->slen - drop);
    r->slen -= drop;
  }
  memcpy (r->stream + r->slen, s, n);
  r->slen += n;
}

//a vote for a text as the station's name: a page that stays votes each time it comes again, the text the
//pages scroll through each time it repeats. A station sends its own name again and again; a song title
//it scrolls between times repeats for a few minutes at most, so it seldom outvotes the name
static void name_vote (rds_dec * r, const uint8_t * s, int n)
{
  if (n > 64) n = 64;
  int at = -1, low = 0;
  for (int i = 0; i < PS_CAND; i++)
  {
    if (r->cand[i].n == n && !memcmp (r->cand[i].t, s, n)) { at = i; break; }
    if (r->cand[i].votes < r->cand[low].votes) low = i;
  }
  if (at < 0)
  {
    at = low;
    memcpy (r->cand[at].t, s, n);
    r->cand[at].n = n;
    r->cand[at].votes = 0;
  }
  r->cand[at].votes++;
}

//the text with the most votes, -1 none yet
static int name_best (const rds_dec * r)
{
  int best = -1;
  for (int i = 0; i < PS_CAND; i++)
    if (r->cand[i].votes && (best < 0 || r->cand[i].votes > r->cand[best].votes)) best = i;
  return best;
}

//the text the stream repeats, if it does: the shortest tail that came twice in a row, with a break in it
//(scrolling wraps round there) or 8 characters long, or else three times. It starts just after a break
//(without one, after the longest run of spaces), the same one whichever page came last: of several,
//the one that sorts first, so pages that alternate always give the same name
static void ps_period (rds_dec * r)
{
  const uint8_t * s = r->stream;
  int n = r->slen;
  for (int p = 4; 2 * p <= n && p <= 64; p++)
  {
    const uint8_t * u = s + n - p;
    if (memcmp (u - p, u, p)) continue;
    const uint8_t * brk = memchr (u, PS_BREAK, p);
    if (!brk && p < 8 && (3 * p > n || memcmp (u - 2 * p, u, p))) continue;
    int text = 0;
    for (int i = 0; i < p; i++) text |= u[i] != ' ' && u[i] != PS_BREAK;
    if (!text) continue;
    int longest = 0;
    if (!brk)
      for (int i = 0; i < p; i++)
      {
        int run = 0;
        while (run < p && u[(i + run) % p] == ' ') run++;
        if (run > longest) longest = run;
      }
    uint8_t t[64], best[64];
    int have = 0;
    for (int i = 0; i < p; i++)
    {
      //a start: just after a break, or (no break) just after a longest run of spaces
      int prev = (i + p - 1) % p, start;
      if (brk) start = u[prev] == PS_BREAK;
      else
      {
        int run = 0;
        while (run < p && u[(prev + p - run) % p] == ' ') run++;
        start = u[i] != ' ' && run == longest;
      }
      if (!start) continue;
      for (int k = 0; k < p; k++) t[k] = u[(i + k) % p];
      if (!have || memcmp (t, best, p) < 0) { memcpy (best, t, p); have = 1; }
    }
    if (have) name_vote (r, best, p);
    return;
  }
}

//a whole PS page: the same as the last one (it stays: the name), or the next one in the stream
static void ps_page (rds_dec * r, const uint8_t * pg)
{
  if (r->page_n && !memcmp (pg, r->page, 8))
  {
    if (++r->page_n == PS_HELD) r->slen = 0; //it stays: a name, not part of a scroll
    if (r->page_n >= PS_HELD) name_vote (r, pg, 8);
    return;
  }
  int ov = 0;
  if (r->page_n && r->slen)
    for (int k = 7; k >= 4; k--)
      if (!memcmp (r->page + 8 - k, pg, k)) { ov = k; break; }
  if (ov) stream_add (r, pg + ov, 8 - ov);
  else
  {
    if (r->slen) { uint8_t b = PS_BREAK; stream_add (r, &b, 1); }
    stream_add (r, pg, 8);
  }
  memcpy (r->page, pg, 8);
  r->page_n = 1;
  ps_period (r);
}

//a PS segment (two characters): a page is the segments 0, 1, 2 and 3 in that order, from blocks that
//checked out; a station that never sends them in order gets whole sets of four instead
static void ps_segment (rds_dec * r, int seg, uint8_t c0, uint8_t c1)
{
  if (++r->ps_since > 32) r->ps_loose = 1;
  if (!r->ps_loose)
  {
    if (seg == 0) r->ps_mask = 0;
    else if (!(r->ps_mask >> (seg - 1) & 1)) { r->ps_mask = 0; return; }
  }
  r->ps[2 * seg] = c0;
  r->ps[2 * seg + 1] = c1;
  r->ps_mask |= 1 << seg;
  if (r->ps_mask != 0xF || (!r->ps_loose && seg != 3)) return;
  r->ps_mask = 0;
  r->ps_since = 0;
  ps_page (r, r->ps);
}

//the radio text is taken once every unit up to its end (0x0D, or the whole 64 or 32) came
static void rt_check (rds_dec * r)
{
  int n = r->rt_b ? 32 : 64, len = n;
  for (int i = 0; i < n; i++)
    if ((r->rt_mask >> (i / 2) & 1) && r->rt[i] == 0x0D) { len = i; break; }
  for (int u = 0; u <= (len - 1) / 2 && u < n / 2; u++)
    if (!(r->rt_mask >> u & 1)) return;
  text_utf8 (r->rt, len, r->rt_done, sizeof(r->rt_done));
}

static void publish (rds_dec * r)
{
  web_rds_info o;
  memset (&o, 0, sizeof(o));
  o.sync = r->sync && !r->fresh;
  int n = r->nhist < 50 ? r->nhist : 50;
  o.good = o.sync && n ? (int)lround (100.0 * (n - __builtin_popcountll (r->hist)) / n) : 0;
  o.groups = r->groups;
  o.pi = r->pi; o.pty = r->pty; o.tp = r->tp; o.ta = r->ta; o.ms = r->ms; o.ecc = r->ecc;
  //the name, or the page shown now until there is one; and while the pages change, the text being
  //scrolled or paged through since the last break
  int best = name_best (r);
  if (best >= 0) bytes_utf8 (r->cand[best].t, r->cand[best].n, o.ps, sizeof(o.ps));
  else if (r->page_n) bytes_utf8 (r->page, 8, o.ps, sizeof(o.ps));
  if (r->page_n && r->page_n < PS_HELD && r->slen)
  {
    int from = r->slen;
    while (from > 0 && r->stream[from - 1] != PS_BREAK) from--;
    if (r->slen - from > 64) from = r->slen - 64;
    bytes_utf8 (r->stream + from, r->slen - from, o.ps_text, sizeof(o.ps_text));
    //nothing to show besides the name when it is the name (a piece of it, or it over and over)
    if (o.ps[0])
    {
      char again[600];
      size_t len = strlen (o.ps), at = 0;
      while (at + len + 1 < sizeof(again) && at < strlen (o.ps_text) + 2 * len + 2)
      {
        memcpy (again + at, o.ps, len);
        again[at + len] = ' ';
        at += len + 1;
      }
      again[at] = 0;
      if (strstr (again, o.ps_text)) o.ps_text[0] = 0;
    }
  }
  if (r->ptyn_mask == 0x3) text_utf8 (r->ptyn, 8, o.ptyn, sizeof(o.ptyn));
  snprintf (o.rt, sizeof(o.rt), "%s", r->rt_done);
  snprintf (o.ct, sizeof(o.ct), "%s", r->ct);
  o.naf = r->naf;
  memcpy (o.af, r->af, sizeof(long) * r->naf);
  pthread_mutex_lock (&pmtx);
  P = o;
  pthread_mutex_unlock (&pmtx);
}

static void group (rds_dec * r)
{
  const uint16_t * b = r->blk;
  const int * ok = r->ok;
  //the PI counts once it came twice in a row
  int pi = ok[0] ? b[0] : (ok[1] && (b[1] >> 11 & 1) && ok[2]) ? b[2] : -1;
  if (pi >= 0)
  {
    r->pi_n = pi == r->pi_cand ? r->pi_n + 1 : 1;
    r->pi_cand = pi;
    if (r->pi_n >= 2 && pi != r->pi)
    {
      if (r->pi >= 0) forget_station (r); //another station on this frequency
      r->pi = r->pi_cand = pi;
      r->pi_n = 2;
    }
  }
  if (!ok[1]) { publish (r); return; }
  //text, frequencies, the clock and the country code only from blocks that checked out as sent: a block
  //"corrected" from more errors than the code can take comes out wrong (the PI and the programme type
  //take corrected ones, as they count only when heard twice)
  int xb = ok[1] == 1, xc = ok[2] == 1, xd = ok[3] == 1;
  int type = b[1] >> 12, ver = b[1] >> 11 & 1;
  r->groups++;
  int tp = b[1] >> 10 & 1, pty = b[1] >> 5 & 31;
  if (tp == r->tp_cand) r->tp = tp;
  if (pty == r->pty_cand) r->pty = pty;
  r->tp_cand = tp;
  r->pty_cand = pty;
  switch (type)
  {
    case 0: //basic tuning: TA, M/S, a PS segment, and in 0A two alternative frequencies
    {
      if (!xb) break;
      r->ta = b[1] >> 4 & 1;
      r->ms = b[1] >> 3 & 1;
      int seg = b[1] & 3;
      if (xd) ps_segment (r, seg, (uint8_t)(b[3] >> 8), (uint8_t)b[3]);
      if (!ver && xc)
      {
        int a = b[2] >> 8, c = b[2] & 0xFF;
        if (a != 250 && c != 250) { af_code (r, a); af_code (r, c); }
      }
      break;
    }
    case 1: //1A variant 0: the extended country code
      if (!ver && xb && xc && (b[2] >> 12 & 7) == 0) r->ecc = b[2] & 0xFF;
      break;
    case 2: //radio text: 4 characters a segment in 2A, 2 in 2B
    {
      if (!xb) break;
      int ab = b[1] >> 4 & 1, seg = b[1] & 15;
      if (ab != r->rt_ab || ver != r->rt_b)
      {
        memset (r->rt, ' ', sizeof(r->rt)); //a new text: the last one stays shown until it is whole
        r->rt_mask = 0;
        r->rt_ab = ab;
        r->rt_b = ver;
      }
      if (!ver && xc)
      {
        r->rt[4 * seg] = (uint8_t)(b[2] >> 8);
        r->rt[4 * seg + 1] = (uint8_t)b[2];
        r->rt_mask |= 1u << (2 * seg);
      }
      if (xd)
      {
        int at = ver ? 2 * seg : 4 * seg + 2;
        r->rt[at] = (uint8_t)(b[3] >> 8);
        r->rt[at + 1] = (uint8_t)b[3];
        r->rt_mask |= 1u << (at / 2);
      }
      rt_check (r);
      break;
    }
    case 4: //4A: clock time
      if (!ver && xb && xc && xd) clock_time (r, b);
      break;
    case 10: //10A: programme type name, 4 characters a segment
    {
      if (ver || !xb || !xc || !xd) break;
      int ab = b[1] >> 4 & 1, seg = b[1] & 1;
      if (ab != r->ptyn_ab) { memset (r->ptyn, ' ', sizeof(r->ptyn)); r->ptyn_mask = 0; r->ptyn_ab = ab; }
      r->ptyn[4 * seg] = (uint8_t)(b[2] >> 8);
      r->ptyn[4 * seg + 1] = (uint8_t)b[2];
      r->ptyn[4 * seg + 2] = (uint8_t)(b[3] >> 8);
      r->ptyn[4 * seg + 3] = (uint8_t)b[3];
      r->ptyn_mask |= 1 << seg;
      break;
    }
    default:
      break;
  }
  publish (r);
}

//--- Blocks -----------------------------------------------------------------

//block index (0 A .. 3 D) a syndrome stands for, -1 none
static int block_of (uint32_t s)
{
  if (s == OFFSET[OFS_A]) return 0;
  if (s == OFFSET[OFS_B]) return 1;
  if (s == OFFSET[OFS_C] || s == OFFSET[OFS_CP]) return 2;
  if (s == OFFSET[OFS_D]) return 3;
  return -1;
}

static void take_block (rds_dec * r, int idx, uint32_t reg, int ok)
{
  if (idx == 0) r->ok[1] = r->ok[2] = r->ok[3] = 0;
  r->blk[idx] = (uint16_t)(reg >> 10);
  r->ok[idx] = ok;
  r->hist = ((r->hist << 1) | (uint64_t)!ok) & ((1ull << 50) - 1);
  if (r->nhist < 50) r->nhist++;
  if (idx == 3)
  {
    if (!r->fresh) group (r); //a new sync's groups count once it is trusted
    r->ok[0] = 0;
  }
}

//a block whose syndrome is a 1 or 2 bit burst off the offset word wanted: corrected, 1
static int correct (rds_dec * r, uint32_t * reg, uint16_t want)
{
  uint32_t s = syndrome (*reg) ^ want;
  for (int i = 0; i < 51; i++)
    if (r->corr_syn[i] == s) { *reg ^= r->corr_pat[i]; return 1; }
  return 0;
}

static void bit (rds_dec * r, int b)
{
  r->reg = ((r->reg << 1) | (uint32_t)b) & 0x3FFFFFF;
  r->nbits++;
  if (!r->sync)
  {
    //hunting: two blocks the right distance apart for their order
    if (r->nbits < 26) return;
    int idx = block_of (syndrome (r->reg));
    if (idx < 0) return;
    int found = 0;
    if (r->h_idx >= 0)
    {
      int apart = (idx - r->h_idx + 4) % 4;
      found = r->nbits - r->h_pos == 26ul * (apart ? apart : 4);
    }
    r->h_idx = idx;
    r->h_pos = r->nbits;
    if (!found) return;
    r->sync = 1;
    r->fresh = 4; //two blocks in step happen on noise every few minutes: four more must check out
    r->run = 0;
    r->hist = 0;
    r->nhist = 0;
    r->bitc = 0;
    r->idx = (idx + 1) % 4;
    take_block (r, idx, r->reg, 1);
    return;
  }
  if (++r->bitc < 26) return;
  r->bitc = 0;
  int idx = r->idx;
  r->idx = (idx + 1) % 4;
  uint32_t reg = r->reg, s = syndrome (reg);
  int ok, fec = !r->fresh && __builtin_popcountll (r->hist) < FEC_BAD;
  if (idx == 2)
  {
    //C in version A groups, C' in version B: when block B didn't come through, either
    int known = r->ok[1], cp = r->blk[1] >> 11 & 1;
    ok = known ? s == OFFSET[cp ? OFS_CP : OFS_C] : (s == OFFSET[OFS_C] || s == OFFSET[OFS_CP]);
    if (!ok && known && fec && correct (r, &reg, OFFSET[cp ? OFS_CP : OFS_C])) ok = 2;
  }
  else
  {
    uint16_t want = OFFSET[idx == 0 ? OFS_A : idx == 1 ? OFS_B : OFS_D];
    ok = s == want ? 1 : fec && correct (r, &reg, want) ? 2 : 0;
  }
  if (r->fresh && !ok)
  {
    r->sync = 0; //a false sync
    r->h_idx = -1;
    publish (r);
    return;
  }
  if (r->fresh) r->fresh--;
  r->run = ok ? 0 : r->run + 1;
  take_block (r, idx, reg, ok);
  if (__builtin_popcountll (r->hist) > LOST_BAD || r->run >= LOST_RUN)
  {
    r->sync = 0; //the station faded, or a bit slipped: hunt again
    r->h_idx = -1;
    publish (r);
  }
}

//--- Symbols ----------------------------------------------------------------

//a symbol strobe: carrier phase, then the biphase pair and the bit
static void symbol (rds_dec * r, float si, float sq)
{
  float c = cosf ((float)r->cph), s = sinf ((float)r->cph);
  float u = si * c + sq * s, v = sq * c - si * s;
  float a = sqrtf (r->pw) + 1e-12f;
  double e = (u >= 0 ? v : -v) / a; //BPSK: what is left in quadrature
  if (e > 1) e = 1; else if (e < -1) e = -1;
  r->cfr += r->cb * e;
  r->cph += r->cfr + r->ca * e;
  if (r->cph > M_PI) r->cph -= 2 * M_PI;
  else if (r->cph < -M_PI) r->cph += 2 * M_PI;

  //a bit's two symbols have opposite signs; the pairing where they always do is the one in step
  float d = u - r->u0;
  int par = (int)(r->nsym & 1);
  r->acc[par] = r->acc[par] * 0.99f + fabsf (d) / a;
  r->nsym++;
  r->u0 = u;
  if (r->acc[!r->pair] > 1.2f * r->acc[r->pair]) r->pair = !r->pair;
  if (par != r->pair) return;
  int raw = d < 0; //+- or -+ (which is 1 doesn't matter: the differential decoding takes the change)
  bit (r, raw ^ r->raw0);
  r->raw0 = raw;
}

//linear interpolation between matched filter outputs, t in outputs
static inline void interp (const rds_dec * r, double t, float * i, float * q)
{
  uint64_t i0 = (uint64_t)t;
  float f = (float)(t - (double)i0);
  int a = (int)(i0 & (RING - 1)), b = (int)((i0 + 1) & (RING - 1));
  *i = r->ri[a] + (r->ri[b] - r->ri[a]) * f;
  *q = r->rq[a] + (r->rq[b] - r->rq[a]) * f;
}

//one matched filter output: symbol timing (Gardner: the midpoint between two strobes is 0 when they
//sit on the symbols, and its sign says which way they are off where the symbols change sign)
static void timing (rds_dec * r, float yi, float yq)
{
  r->ri[r->k & (RING - 1)] = yi;
  r->rq[r->k & (RING - 1)] = yq;
  r->k++;
  while (r->tn + 1 <= (double)(r->k - 1))
  {
    float si, sq, mi, mq;
    interp (r, r->tn, &si, &sq);
    interp (r, r->tn - r->sps / 2, &mi, &mq);
    r->pw += (si * si + sq * sq - r->pw) * 0.01f;
    float e = ((r->si0 - si) * mi + (r->sq0 - sq) * mq) / (r->pw + 1e-12f);
    if (e > 1) e = 1; else if (e < -1) e = -1;
    r->tn += r->sps * (1.0 + T_GAIN * e);
    r->si0 = si; r->sq0 = sq;
    symbol (r, si, sq);
  }
}

//--- Public -----------------------------------------------------------------

rds_dec * rds_new (double fs, int max_n)
{
  rds_dec * r = calloc (1, sizeof(*r));
  if (!r) return NULL;
  r->fs = fs;
  double w = 2 * M_PI * RDS_F / fs;
  r->wr = (float)cos (w); r->wi = (float)-sin (w);
  r->dec = (int)(fs / RDS_FS);
  if (r->dec < 1) r->dec = 1;
  r->fsr = fs / r->dec;
  r->sps = r->fsr / RDS_SYM;

  //low pass: Kaiser windowed sinc
  double beta = 0.1102 * (RDS_ATT - 8.7);
  r->nt = ((int)ceil ((RDS_ATT - 8.0) / (2.285 * 2 * M_PI * (RDS_STOP - RDS_PASS) / fs)) + 1 + 3) & ~3;
  r->h = malloc (sizeof(float) * r->nt);
  r->bi = malloc (sizeof(float) * (r->nt + r->dec + max_n));
  r->bq = malloc (sizeof(float) * (r->nt + r->dec + max_n));

  //matched filter: root raised cosine, roll-off 1, over RRC_SPAN symbols each side
  r->nm = ((int)(2 * RRC_SPAN * r->sps) + 1 + 3) & ~3;
  int xcap = r->nm + max_n / r->dec + 8;
  r->hm = malloc (sizeof(float) * r->nm);
  r->xi = malloc (sizeof(float) * xcap);
  r->xq = malloc (sizeof(float) * xcap);
  if (!r->h || !r->bi || !r->bq || !r->hm || !r->xi || !r->xq) { rds_free (r); return NULL; }
  double fc = (RDS_PASS + RDS_STOP) / 2, sum = 0;
  for (int j = 0; j < r->nt; j++)
  {
    double t = j - (r->nt - 1) / 2.0, u = t / (r->nt / 2.0), x = 2 * fc / fs;
    double s = fabs (t) < 1e-9 ? x : sin (M_PI * x * t) / (M_PI * t);
    sum += r->h[j] = (float)(s * bessel_i0 (beta * sqrt (fmax (0.0, 1 - u * u))) / bessel_i0 (beta));
  }
  for (int j = 0; j < r->nt; j++) r->h[j] = (float)(r->h[j] / sum);
  for (int j = 0; j < r->nm; j++)
  {
    double t = (j - (r->nm - 1) / 2.0) / r->sps, v;
    if (fabs (t) < 1e-9) v = 4 / M_PI;
    else if (fabs (fabs (t) - 0.25) < 1e-9) v = 1;
    else v = 4 * cos (2 * M_PI * t) / (M_PI * (1 - 16 * t * t));
    r->hm[j] = (float)(v / r->sps);
  }

  //carrier loop: 20 Hz wide, damping 0.707, updated every symbol
  double bt = 20.0 / RDS_SYM, z = 0.707, th = bt / (z + 0.25 / z), dn = 1 + 2 * z * th + th * th;
  r->ca = 4 * z * th / dn;
  r->cb = 4 * th * th / dn;

  int n = 0;
  for (int i = 0; i < 26; i++) { r->corr_pat[n] = 1u << i; r->corr_syn[n++] = (uint16_t)syndrome (1u << i); }
  for (int i = 0; i < 25; i++) { r->corr_pat[n] = 3u << i; r->corr_syn[n++] = (uint16_t)syndrome (3u << i); }
  rds_reset (r);
  return r;
}

void rds_free (rds_dec * r)
{
  if (!r) return;
  free (r->h); free (r->bi); free (r->bq); free (r->hm); free (r->xi); free (r->xq);
  free (r);
}

void rds_reset (rds_dec * r)
{
  if (!r) return;
  r->mr = 1; r->mi = 0; r->mn = 0;
  r->blen = r->bpos = 0;
  r->xlen = r->xpos = 0;
  memset (r->ri, 0, sizeof(r->ri)); memset (r->rq, 0, sizeof(r->rq));
  r->k = 0;
  r->tn = r->sps;
  r->si0 = r->sq0 = 0;
  r->pw = 0;
  r->cph = r->cfr = 0;
  r->u0 = 0;
  r->acc[0] = r->acc[1] = 0;
  r->nsym = 0;
  r->pair = 0;
  r->raw0 = 0;
  r->reg = 0;
  r->nbits = 0;
  r->sync = 0;
  r->h_idx = -1;
  r->hist = 0;
  r->nhist = 0;
  memset (r->ok, 0, sizeof(r->ok));
  forget_station (r);
  publish (r);
}

void rds_mpx (rds_dec * r, const float * m, int n)
{
  if (!r || n <= 0) return;
  //mixed down from 57 kHz
  for (int k = 0; k < n; k++)
  {
    r->bi[r->blen + k] = m[k] * r->mr;
    r->bq[r->blen + k] = m[k] * r->mi;
    float a = r->mr * r->wr - r->mi * r->wi;
    r->mi = r->mr * r->wi + r->mi * r->wr;
    r->mr = a;
    if (++r->mn >= 1024)
    {
      float g = 1.5f - 0.5f * (r->mr * r->mr + r->mi * r->mi); //back to magnitude 1
      r->mr *= g; r->mi *= g;
      r->mn = 0;
    }
  }
  r->blen += n;
  //low pass, decimated
  while (r->bpos + r->nt <= r->blen)
  {
    r->xi[r->xlen] = dot (r->h, r->bi + r->bpos, r->nt);
    r->xq[r->xlen] = dot (r->h, r->bq + r->bpos, r->nt);
    r->xlen++;
    r->bpos += r->dec;
  }
  int drop = r->bpos < r->blen ? r->bpos : r->blen;
  memmove (r->bi, r->bi + drop, sizeof(float) * (r->blen - drop));
  memmove (r->bq, r->bq + drop, sizeof(float) * (r->blen - drop));
  r->blen -= drop;
  r->bpos -= drop;
  //matched filter, then the timing
  while (r->xpos + r->nm <= r->xlen)
  {
    timing (r, dot (r->hm, r->xi + r->xpos, r->nm), dot (r->hm, r->xq + r->xpos, r->nm));
    r->xpos++;
  }
  memmove (r->xi, r->xi + r->xpos, sizeof(float) * (r->xlen - r->xpos));
  memmove (r->xq, r->xq + r->xpos, sizeof(float) * (r->xlen - r->xpos));
  r->xlen -= r->xpos;
  r->xpos = 0;
}

void rds_get (web_rds_info * out)
{
  pthread_mutex_lock (&pmtx);
  *out = P;
  pthread_mutex_unlock (&pmtx);
}

void rds_clear (void)
{
  web_rds_info o;
  memset (&o, 0, sizeof(o));
  o.pi = o.pty = o.tp = o.ta = o.ms = o.ecc = -1;
  pthread_mutex_lock (&pmtx);
  P = o;
  pthread_mutex_unlock (&pmtx);
}
