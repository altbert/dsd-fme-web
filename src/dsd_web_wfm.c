/*-------------------------------------------------------------------------------
 * dsd_web_wfm.c
 * DSD-FME Web Interface: broadcast FM (wideband FM, mono and stereo)
 *
 * The decoder's RTL demodulator is narrowband (4 to 24 kHz), and a broadcast
 * station is 200 kHz wide. So this demodulates the raw IQ the spectrum gets
 * (dsd_spectrum.c keeps it in a ring, the tuned frequency at 0 Hz) on a thread
 * of its own, and streams the audio to the page:
 *
 *   IQ at the capture rate -> channel filter (100 kHz each side of the carrier),
 *     decimated to 250-500 kSPS (the IF; a capture under 500 kSPS is the IF as is)
 *   -> FM discriminator: the multiplex, 1.0 = 75 kHz deviation
 *   -> 19 kHz pilot: a complex resonator keeps it (no phase shift at 19 kHz) and a
 *     PLL locks on it; stereo while the lock holds
 *   -> L = MPX + (L-R), R = MPX - (L-R), the L-R subcarrier at 38 kHz brought down
 *     with twice the pilot's phase
 *   -> 15 kHz low pass and resampling to 48 kHz in one polyphase filter
 *   -> DC block, de-emphasis (50 or 75 us), int16 to the page
 *
 * The multiplex also goes to the RDS decoder (dsd_web_rds.c), and the pilot's
 * level is measured; both show in the system picture (wfm_system_json).
 *
 * Runs while the decoder is set to "wfm" (dsd_web.c), with -i rtl or rtltcp
 * (no IQ otherwise). The narrowband decoder keeps running on the same signal;
 * its audio isn't sent meanwhile (web_audio_push).
 *
 * The pilot PLL (its loop constants, the NCO update and the lock test), the
 * fast arctangent and the de-emphasis filter are ported from CuteSDR's
 * dsp/wfmdemod.cpp, under its license:
 *
 *   This Software is released under the "Simplified BSD License"
 *   Copyright 2011 Moe Wheatley. All rights reserved.
 *
 *   Redistribution and use in source and binary forms, with or without modification, are
 *   permitted provided that the following conditions are met:
 *
 *      1. Redistributions of source code must retain the above copyright notice, this list of
 *         conditions and the following disclaimer.
 *
 *      2. Redistributions in binary form must reproduce the above copyright notice, this list
 *         of conditions and the following disclaimer in the documentation and/or other materials
 *         provided with the distribution.
 *
 *   THIS SOFTWARE IS PROVIDED BY Moe Wheatley ``AS IS'' AND ANY EXPRESS OR IMPLIED
 *   WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND
 *   FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL Moe Wheatley OR
 *   CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 *   CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 *   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
 *   ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 *   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 *   ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *   The views and conclusions contained in the software and documentation are those of the
 *   authors and should not be interpreted as representing official policies, either expressed
 *   or implied, of Moe Wheatley.
 *-----------------------------------------------------------------------------*/

#include "dsd_web.h"
#include <pthread.h>

#define WFM_DEV   75000.0  //deviation (Hz) the multiplex's 1.0 stands for
#define IF_PASS   100000.0 //channel filter: passband edge, Hz from the carrier
#define IF_MIN    250000.0 //the IQ is decimated to no less than this
#define IF_ATT    60.0     //dB the channel filter stops
#define AF_PASS   15000.0  //audio passband
#define AF_STOP   19000.0  //audio stopband, from the pilot up
#define AF_ATT    70.0
#define AF_RATE   48000
#define AF_GAIN   0.7f     //3 dB of headroom: L and R reach 0.9 at full deviation, and stations go over it
#define PHASES    256      //the resampler's filter phases (a 1/512 sample timing step: -65 dB at 15 kHz)
#define CHUNK     32768    //complex samples read at a time
#define PILOT     19000.0
#define PILOT_BW  100.0    //Hz each side of 19 kHz the resonator passes at half power (1 degree of phase 2 Hz off)

//from CuteSDR's wfmdemod.cpp
#define PILOTPLL_RANGE 20.0  //maximum deviation limit of PLL
#define PILOTPLL_BW 10.0     //natural frequency ~loop bandwidth
#define PILOTPLL_ZETA .707   //PLL Loop damping factor
#define LOCK_TIMECONST .5    //Lock filter time in seconds
#define LOCK_MAG_THRESHOLD 0.05 //Lock error magnitude threshold

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER; //the settings and the info
static struct
{
  pthread_t thread;
  int running;
  volatile int stop;
  int want_stereo, deemph;   //settings (web_settings.json)
  web_wfm_info info;         //what the thread reports
} F = { .want_stereo = 1, .deemph = 50 };

//the demodulator (worker thread only)
typedef struct
{
  uint32_t fs;               //IQ rate it is built for, 0 none
  int d1, n1;                //channel filter: decimation and taps (no taps: the IQ is the IF)
  float * h1;
  float * bi, * bq;          //its input, history and new samples
  int blen, bpos;            //samples held, and where the next output's taps start
  double fs1;                //IF rate
  float zi, zq;              //previous IF sample, for the discriminator
  float k_fm;                //radians a sample -> multiplex
  float rc, rs, rg;          //pilot resonator: r cos w, r sin w and 1 - r...
  float pr, pm;              //...and its output
  double ph, fr, f_lo, f_hi, alpha, beta, err, err_a; //pilot PLL
  int locked;
  float blend, blend_a, blend_to; //share of L-R mixed in (0 mono, 1 stereo), its step a sample, its target
  float k_sub;               //gain that brings the 38 kHz subcarrier back to the level of L+R
  int n2;                    //resampler: taps of each phase...
  float * h2;                //...PHASES rows of them
  float * al, * ar;          //L and R at the IF rate, history and new
  int alen, acap;
  double t, step;            //the next output's time in al / ar samples, IF samples per output sample
  int16_t * out;
  int ocap;
  float de_a, de_l, de_r;    //de-emphasis
  int de_us;
  float dc_a, dc_l, dc_r;    //DC block
  float peak;                //of the chunk's audio
  double pilot;              //the pilot's amplitude over the last chunk (1.0 = full deviation)
  float * mpx;               //the chunk's multiplex, for RDS
  int mlen;
  rds_dec * rds;
  long rds_hold;             //IQ samples after a retune that may still be the old frequency's: RDS waits them out
  double pacc;               //the pilot resonator's power, summed over the chunk
} dsp;

//--- From CuteSDR's wfmdemod.cpp --------------------------------------------

//fast arctangent, |error| < 0.005 rad
static inline float arctan2 (float y, float x)
{
  float angle;
  if (x == 0.0f)
  { //avoid divide by zero and just return angle
    if (y > 0.0f) return (float)(M_PI / 2);
    if (y == 0.0f) return 0.0f;
    return (float)(-M_PI / 2);
  }
  float z = y / x;
  if (fabsf (z) < 1.0f)
  {
    angle = z / (1.0f + 0.2854f * z * z);
    if (x < 0.0f)
    {
      if (y < 0.0f) return angle - (float)M_PI;
      return angle + (float)M_PI;
    }
  }
  else
  {
    angle = (float)(M_PI / 2) - z / (z * z + 0.2854f);
    if (y < 0.0f) return angle - (float)M_PI;
  }
  return angle;
}

//InitPilotPll, with the NCO started on 19 kHz in radians a sample (the original starts it on -19000
//and lets the first clamp bring it in range) and the error average on "no lock" rather than 0
static void pilot_pll_init (dsp * d)
{
  double norm = 2 * M_PI / d->fs1; //to normalize Hz to radians
  d->ph = 0;
  d->fr = PILOT * norm;
  d->f_lo = (PILOT - PILOTPLL_RANGE) * norm; //clamp FM PLL NCO
  d->f_hi = (PILOT + PILOTPLL_RANGE) * norm;
  d->alpha = 2.0 * PILOTPLL_ZETA * PILOTPLL_BW * norm;
  d->beta = (d->alpha * d->alpha) / (4.0 * PILOTPLL_ZETA * PILOTPLL_ZETA);
  d->err = 1.0;
  d->err_a = 1.0 - exp (-1.0 / (d->fs1 * LOCK_TIMECONST));
  d->locked = 0;
}

//InitDeemphasis: a one pole low pass with its corner at 1 / (2 pi T), here at the audio rate
static void deemph_init (dsp * d, int us)
{
  d->de_us = us;
  d->de_a = us > 0 ? (float)(1.0 - exp (-1.0 / (AF_RATE * us * 1e-6))) : 1.0f;
}

//--- Filter design ----------------------------------------------------------

typedef float v4sf __attribute__ ((vector_size (16)));
static inline v4sf v4_load (const float * p) { v4sf v; memcpy (&v, p, sizeof(v)); return v; }

//taps times samples, n a multiple of 4 (GCC and Clang make SSE or NEON of it)
static inline float dot (const float * h, const float * x, int n)
{
  v4sf a = { 0, 0, 0, 0 }, b = { 0, 0, 0, 0 };
  int i = 0;
  for (; i + 8 <= n; i += 8)
  {
    a += v4_load (h + i) * v4_load (x + i);
    b += v4_load (h + i + 4) * v4_load (x + i + 4);
  }
  for (; i < n; i += 4) a += v4_load (h + i) * v4_load (x + i);
  a += b;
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

//Kaiser window: beta for att dB, and the taps a transition of dw Hz at rate fs takes (a multiple of 4)
static double kaiser_beta (double att) { return 0.1102 * (att - 8.7); } //att over 50 dB
static int kaiser_taps (double att, double dw, double fs)
{
  int n = (int)ceil ((att - 8.0) / (2.285 * 2 * M_PI * dw / fs)) + 1;
  return (n + 3) & ~3;
}

//windowed sinc low pass with its cutoff at fc (rate fs), t samples from its centre, the window
//reaching half samples each side
static double lp_tap (double t, double half, double fc, double fs, double beta)
{
  double u = t / half;
  if (u <= -1 || u >= 1) return 0;
  double x = 2 * fc / fs;
  double s = fabs (t) < 1e-9 ? x : sin (M_PI * x * t) / (M_PI * t);
  return s * bessel_i0 (beta * sqrt (1 - u * u)) / bessel_i0 (beta);
}

//--- The demodulator --------------------------------------------------------

static void dsp_free (dsp * d)
{
  free (d->h1); free (d->bi); free (d->bq); free (d->h2); free (d->al); free (d->ar); free (d->out);
  free (d->mpx);
  rds_free (d->rds);
  memset (d, 0, sizeof(*d));
}

//back to the start: a retune, or the samples don't follow on
static void dsp_reset (dsp * d)
{
  d->blen = d->bpos = 0;
  d->zi = d->zq = 0;
  d->pr = d->pm = 0;
  pilot_pll_init (d);
  d->blend = 0;
  d->alen = 0;
  d->t = d->n2 / 2 - 1; //the first output's taps start at the first sample
  d->de_l = d->de_r = 0;
  d->dc_l = d->dc_r = 0;
  d->mlen = 0;
  rds_reset (d->rds);
  //the transfers in flight when the dongle retuned (web_retune_settle, librtlsdr's 131072 samples each)
  d->rds_hold = (long)((0.25 + 2.0 * 131072.0 / d->fs) * d->fs);
}

static int dsp_build (dsp * d, uint32_t fs)
{
  int us = d->de_us;
  dsp_free (d);
  d->fs = fs;
  d->d1 = fs >= 2 * IF_MIN ? (int)(fs / IF_MIN) : 1;
  d->fs1 = (double)fs / d->d1;
  if (d->d1 > 1)
  {
    //what lands in the passband when decimated comes from the IF rate less the passband on
    double stop = d->fs1 - IF_PASS, beta = kaiser_beta (IF_ATT);
    d->n1 = kaiser_taps (IF_ATT, stop - IF_PASS, fs);
    d->h1 = malloc (sizeof(float) * d->n1);
    d->bi = malloc (sizeof(float) * (CHUNK + d->n1 + d->d1));
    d->bq = malloc (sizeof(float) * (CHUNK + d->n1 + d->d1));
    if (!d->h1 || !d->bi || !d->bq) { dsp_free (d); return -1; }
    double sum = 0;
    for (int j = 0; j < d->n1; j++)
      sum += d->h1[j] = (float)lp_tap (j - (d->n1 - 1) / 2.0, d->n1 / 2.0, (IF_PASS + stop) / 2, fs, beta);
    for (int j = 0; j < d->n1; j++) d->h1[j] = (float)(d->h1[j] / sum);
  }
  d->k_fm = (float)(d->fs1 / (2 * M_PI * WFM_DEV));
  double r = 1 - 2 * M_PI * PILOT_BW / d->fs1, w = 2 * M_PI * PILOT / d->fs1;
  d->rc = (float)(r * cos (w)); d->rs = (float)(r * sin (w)); d->rg = (float)(1 - r);
  d->blend_a = (float)(1.0 / (0.05 * d->fs1)); //50 ms from mono to stereo and back
  //the discriminator averages the frequency over an IF sample, which takes sinc(f / IF rate) off a
  //frequency f of the multiplex: 2.3 % at 38 kHz and 252 kSPS, enough to leave -38 dB of crosstalk
  double x = M_PI * 2 * PILOT / d->fs1;
  d->k_sub = (float)(x / sin (x));

  //resampler: row p holds the low pass at a fraction p / PHASES of a sample, so the output at
  //time n + p / PHASES is row p times the samples from n - n2/2 + 1 on. Each row sums to 1
  d->n2 = kaiser_taps (AF_ATT, AF_STOP - AF_PASS, d->fs1);
  d->step = d->fs1 / AF_RATE;
  int ifmax = CHUNK / d->d1 + d->n1 / d->d1 + 8; //IF samples one chunk makes, at most
  d->acap = d->n2 + ifmax + 16;
  d->ocap = 2 * (int)(d->acap / d->step + 16);
  d->h2 = malloc (sizeof(float) * PHASES * d->n2);
  d->al = malloc (sizeof(float) * d->acap);
  d->ar = malloc (sizeof(float) * d->acap);
  d->out = malloc (sizeof(int16_t) * d->ocap);
  d->mpx = malloc (sizeof(float) * ifmax);
  d->rds = rds_new (d->fs1, ifmax);
  if (!d->h2 || !d->al || !d->ar || !d->out || !d->mpx || !d->rds) { dsp_free (d); return -1; }
  double beta = kaiser_beta (AF_ATT), half = d->n2 / 2.0;
  for (int p = 0; p < PHASES; p++)
  {
    float * h = d->h2 + (size_t)p * d->n2;
    double sum = 0;
    for (int j = 0; j < d->n2; j++)
      sum += h[j] = (float)lp_tap (half - 1 - j + (double)p / PHASES, half, (AF_PASS + AF_STOP) / 2, d->fs1, beta);
    for (int j = 0; j < d->n2; j++) h[j] = (float)(h[j] / sum);
  }
  d->dc_a = (float)(1.0 - exp (-2 * M_PI * 5.0 / AF_RATE)); //5 Hz
  deemph_init (d, us);
  dsp_reset (d);
  return 0;
}

//one IF sample: discriminator, pilot, L and R
static inline void fm_sample (dsp * d, float i, float q)
{
  float re = i * d->zi + q * d->zq, im = q * d->zi - i * d->zq;
  d->zi = i; d->zq = q;
  float m = atan2f (im, re) * d->k_fm;

  //the resonator keeps the +19 kHz half of the pilot, with no phase shift at 19 kHz
  float pr = d->rg * m + d->rc * d->pr - d->rs * d->pm;
  float pm = d->rs * d->pr + d->rc * d->pm;
  d->pr = pr; d->pm = pm;
  d->pacc += pr * pr + pm * pm;
  d->mpx[d->mlen++] = m;

  //ProcessPilotPll: the pilot's phase against the NCO's drives the NCO
  float s = sinf ((float)d->ph), c = cosf ((float)d->ph);
  float er = c * pr + s * pm, ei = c * pm - s * pr; //pilot times e^-j ph
  double e = arctan2 (ei, er);
  d->fr += d->beta * e;
  if (d->fr > d->f_hi) d->fr = d->f_hi;
  else if (d->fr < d->f_lo) d->fr = d->f_lo;
  d->ph += d->fr + d->alpha * e;
  if (d->ph > M_PI) d->ph -= 2 * M_PI;
  d->err = (1.0 - d->err_a) * d->err + d->err_a * e * e;

  //the pilot is sin(psi) and the NCO follows it as cos(ph) = sin(ph + pi/2), so the subcarrier,
  //sin(2 psi), is -sin(2 ph) = -2 s c; L-R = 2 m sin(2 psi), the low pass leaving the audio
  float diff = -4.0f * d->k_sub * m * s * c * d->blend;
  d->blend += (d->blend_to - d->blend) * d->blend_a;
  d->al[d->alen] = m + diff;
  d->ar[d->alen] = m - diff;
  d->alen++;
}

//n complex samples in; returns the audio frames written to d->out (channels interleaved)
static int dsp_run (dsp * d, const int16_t * iq, int n, int stereo, int ch)
{
  //lock and unlock with some hysteresis (the original tests the threshold alone)
  if (!d->locked && d->err < LOCK_MAG_THRESHOLD) d->locked = 1;
  else if (d->locked && d->err > 2 * LOCK_MAG_THRESHOLD) d->locked = 0;
  d->blend_to = stereo && d->locked ? 1.0f : 0.0f;

  //the RTL's 8-bit samples center on 127.5 and have 127 taken off: 0.5 too much in I and Q
  if (d->n1)
  {
    for (int k = 0; k < n; k++)
    {
      d->bi[d->blen + k] = (float)iq[2 * k] - 0.5f;
      d->bq[d->blen + k] = (float)iq[2 * k + 1] - 0.5f;
    }
    d->blen += n;
    while (d->bpos + d->n1 <= d->blen)
    {
      fm_sample (d, dot (d->h1, d->bi + d->bpos, d->n1), dot (d->h1, d->bq + d->bpos, d->n1));
      d->bpos += d->d1;
    }
    int drop = d->bpos < d->blen ? d->bpos : d->blen;
    memmove (d->bi, d->bi + drop, sizeof(float) * (d->blen - drop));
    memmove (d->bq, d->bq + drop, sizeof(float) * (d->blen - drop));
    d->blen -= drop;
    d->bpos -= drop;
  }
  else
    for (int k = 0; k < n; k++) fm_sample (d, (float)iq[2 * k] - 0.5f, (float)iq[2 * k + 1] - 0.5f);
  //the resonator gives half the pilot's amplitude: 2 |p| is its share of the full deviation
  d->pilot = d->mlen ? 2.0 * sqrt (d->pacc / d->mlen) : 0;
  d->pacc = 0;
  if (d->rds_hold > 0) d->rds_hold -= n;
  else rds_mpx (d->rds, d->mpx, d->mlen);
  d->mlen = 0;

  //15 kHz low pass and 48 kHz out
  int half = d->n2 / 2, frames = 0;
  float peak = 0;
  while (frames * ch + ch <= d->ocap)
  {
    long long q = llround (d->t * PHASES);
    long long s0 = q / PHASES - half + 1;
    if (s0 + d->n2 > d->alen) break;
    const float * h = d->h2 + (size_t)(q % PHASES) * d->n2;
    float l = dot (h, d->al + s0, d->n2);
    float r = ch == 2 ? dot (h, d->ar + s0, d->n2) : l;
    d->dc_l += (l - d->dc_l) * d->dc_a; l -= d->dc_l;
    d->dc_r += (r - d->dc_r) * d->dc_a; r -= d->dc_r;
    d->de_l = (1.0f - d->de_a) * d->de_l + d->de_a * l; //ProcessDeemphasisFilter
    d->de_r = (1.0f - d->de_a) * d->de_r + d->de_a * r;
    float v[2] = { d->de_l * AF_GAIN, d->de_r * AF_GAIN };
    for (int c = 0; c < ch; c++)
    {
      float a = fabsf (v[c]);
      if (a > peak) peak = a;
      long x = lrintf (v[c] * 32767.0f);
      d->out[frames * ch + c] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
    }
    frames++;
    d->t += d->step;
  }
  //drop what no later output needs
  int keep = (int)floor (d->t) - half;
  if (keep > d->alen) keep = d->alen;
  if (keep > 0)
  {
    memmove (d->al, d->al + keep, sizeof(float) * (d->alen - keep));
    memmove (d->ar, d->ar + keep, sizeof(float) * (d->alen - keep));
    d->alen -= keep;
    d->t -= keep;
  }
  d->peak = peak;
  return frames;
}

//--- Thread -----------------------------------------------------------------

static void send_audio (const int16_t * pcm, int frames, int ch)
{
  if (frames <= 0 || !(web_server_subs () & WEB_SUB_AUDIO)) return;
  size_t body = (size_t)frames * ch * sizeof(int16_t);
  uint8_t * msg = malloc (8 + body);
  if (!msg) return;
  //as web_audio_push: type, channels, 0 = int16, rate / 100, padding
  msg[0] = WEB_BIN_AUDIO;
  msg[1] = (uint8_t)ch;
  msg[2] = 0;
  msg[3] = (uint8_t)((AF_RATE / 100) & 0xFF);
  msg[4] = (uint8_t)((AF_RATE / 100) >> 8);
  msg[5] = msg[6] = msg[7] = 0;
  memcpy (msg + 8, pcm, body);
  web_broadcast (WEB_KIND_AUDIO, WS_OP_BINARY, msg, 8 + body, WEB_SUB_AUDIO);
  free (msg);
}

static void * worker (void * arg)
{
  UNUSED(arg);
  dsp d;
  memset (&d, 0, sizeof(d));
  int16_t * iq = malloc (sizeof(int16_t) * 2 * CHUNK);
  uint64_t pos = 0, mark = 0;
  int pending = 1;      //reset before the next samples
  float level = 0;
  double pilot = 0;     //its amplitude, averaged over about a second
  while (!F.stop && iq)
  {
    uint32_t rate = 0;
    int restart = 0;
    int n = spectrum_read_iq (&pos, &mark, iq, CHUNK, &rate, &restart);
    pending |= restart;
    if (n <= 0)
    {
      struct timespec ts = { 0, 5000000 };
      nanosleep (&ts, NULL);
      continue;
    }
    pthread_mutex_lock (&mtx);
    int stereo = F.want_stereo, us = F.deemph;
    pthread_mutex_unlock (&mtx);
    if (rate != d.fs)
    {
      if (dsp_build (&d, rate) < 0) { fprintf (stderr, "Broadcast FM: out of memory\n"); break; }
      pending = 0;
    }
    else if (pending) { dsp_reset (&d); pending = 0; }
    if (us != d.de_us) deemph_init (&d, us);
    int ch = stereo ? 2 : 1;
    int frames = dsp_run (&d, iq, n, stereo, ch);
    send_audio (d.out, frames, ch);

    float decay = expf (-(float)n / rate / 0.3f);
    level = d.peak > level * decay ? d.peak : level * decay;
    double pa = 1.0 - exp (-(double)n / rate);
    pilot = restart ? d.pilot : pilot + (d.pilot - pilot) * pa;
    pthread_mutex_lock (&mtx);
    F.info.rate_in = (int)rate;
    F.info.rate_if = (int)lround (d.fs1);
    F.info.pilot = d.locked;
    F.info.stereo = d.locked && stereo;
    F.info.level = (int)lroundf (level * 100.0f);
    F.info.pilot_pct = pilot * 100.0;
    pthread_mutex_unlock (&mtx);
  }
  dsp_free (&d);
  free (iq);
  return NULL;
}

//--- Public -----------------------------------------------------------------

void wfm_start (void)
{
  if (F.running) return;
  F.stop = 0;
  pthread_mutex_lock (&mtx);
  memset (&F.info, 0, sizeof(F.info));
  pthread_mutex_unlock (&mtx);
  if (pthread_create (&F.thread, NULL, worker, NULL) == 0) F.running = 1;
  else fprintf (stderr, "Broadcast FM: unable to start its thread\n");
}

void wfm_stop (void)
{
  if (!F.running) return;
  F.stop = 1;
  pthread_join (F.thread, NULL);
  F.running = 0;
  rds_clear ();
}

int wfm_running (void)
{
  return F.running;
}

void wfm_configure (int stereo, int deemph_us)
{
  pthread_mutex_lock (&mtx);
  F.want_stereo = stereo ? 1 : 0;
  F.deemph = deemph_us == 75 ? 75 : deemph_us == 0 ? 0 : 50;
  pthread_mutex_unlock (&mtx);
}

void wfm_get (web_wfm_info * out)
{
  pthread_mutex_lock (&mtx);
  *out = F.info;
  out->want_stereo = F.want_stereo;
  out->deemph = F.deemph;
  pthread_mutex_unlock (&mtx);
  out->running = F.running;
  if (!out->running) { out->stereo = out->pilot = out->level = out->rate_in = out->rate_if = 0; out->pilot_pct = 0; }
}

//decoder thread (the system picture, dsd_web_data.c): the station's RDS, the pilot, the settings
void wfm_system_json (jb * b)
{
  web_wfm_info fm;
  wfm_get (&fm);
  if (!fm.running) return;
  web_rds_info r;
  rds_get (&r);
  jb_obj (b, "fm");
  jb_bool (b, "stereo", fm.stereo);
  jb_bool (b, "pilot", fm.pilot);
  if (fm.pilot) jb_dbl (b, "pilot_pct", fm.pilot_pct, 1);
  jb_int (b, "deemph", fm.deemph);
  jb_obj (b, "rds");
  jb_bool (b, "sync", r.sync);
  jb_int (b, "good", r.good);
  jb_uint (b, "groups", r.groups);
  if (r.pi >= 0) jb_hex (b, "pi", (unsigned)r.pi, 4);
  if (r.ps[0]) jb_str (b, "ps", r.ps);
  if (r.ps_text[0]) jb_str (b, "ps_text", r.ps_text);
  if (r.rt[0]) jb_str (b, "rt", r.rt);
  if (r.ptyn[0]) jb_str (b, "ptyn", r.ptyn);
  if (r.pty >= 0) jb_int (b, "pty", r.pty);
  if (r.tp >= 0) jb_bool (b, "tp", r.tp);
  if (r.ta >= 0) jb_bool (b, "ta", r.ta);
  if (r.ms >= 0) jb_str (b, "ms", r.ms ? "music" : "speech");
  if (r.ecc >= 0) jb_hex (b, "ecc", (unsigned)r.ecc, 2);
  if (r.ct[0]) jb_str (b, "ct", r.ct);
  jb_arr (b, "af");
  for (int i = 0; i < r.naf; i++) jb_int (b, NULL, r.af[i]);
  jb_arr_end (b);
  jb_obj_end (b);
  jb_obj_end (b);
}
