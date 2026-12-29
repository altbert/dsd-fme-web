# DSD-FME Web Interface

DSD-FME includes an optional browser-based client: a live FFT spectrum +
waterfall (like GQRX/SDR++), frequency scanning, conventional auto-tune and
auto-decode, decoded-audio streaming, the full decoder control surface, and
encrypted-comms key entry. It is served by a small embedded HTTP/WebSocket
server inside `dsd-fme` itself — no extra dependencies, nothing else to run.

## Enabling it

```
dsd-fme -i rtl --web 8080
```

Then open `http://localhost:8080/` in a browser.

| Flag | Meaning |
|------|---------|
| `--web [bind:]port` | Enable the server. Default bind is `127.0.0.1`, default port `8080`. |
| `--web 0.0.0.0:8080` | Listen on all interfaces (LAN access). **Set a password if you do this.** |
| `--web-pass <pw>` | Require a password before any control works. |
| `--web-root <dir>` | Serve the UI from a directory on disk (for UI development) instead of the copy embedded in the binary. |

The web interface runs alongside everything else — you can use it on its own,
or together with the `-N` NCurses terminal and the usual audio output.

### Examples

```
# Localhost only, RTL-SDR input, pick a frequency / mode in the browser
dsd-fme -i rtl --web 8080

# DMR trunking on a LAN, password protected
dsd-fme -fs -i rtl:0:450M:0:-2:12 -T -C connect_plus_chan.csv -G group.csv \
        --web 0.0.0.0:8080 --web-pass hunter2

# Any other SDR through SDR++: audio over TCP, tuning over rigctl (no spectrum, see below)
dsd-fme -i tcp -U 4532 --web 8080
```

## Receivers: RTL-SDR and other SDRs

DSD-FME opens RTL-SDR dongles itself. Any other radio works through SDR
software that demodulates the signal and sends DSD-FME the audio.

| Input | Radio | What the web page can do |
|-------|-------|--------------------------|
| `-i rtl` | RTL-SDR dongle on this computer | Everything |
| `-i rtltcp:host:port:...` | RTL-SDR dongle on another machine running `rtl_tcp` | Everything in principle, but untested; the capture rate, bandwidth and RTL AGC controls don't work over rtl_tcp yet ([TODO](../TODO.md)) |
| `-i tcp -U 4532` | Anything SDR++ supports: HackRF, Airspy, SDRplay, LimeSDR, PlutoSDR, … | Decode and tune; no spectrum, waterfall, band scan, broadcast FM or RTL settings |
| `-i tcp` or `-i pulse` alone | Any radio, any SDR program | Decode; you tune in the SDR program |

**Other SDRs through SDR++.** In SDR++, set the VFO's audio sink to
*Network* (TCP, port 7355, where `-i tcp` connects by default) and enable the
*Rigctl Server* module (port 4532). Then run `dsd-fme -i tcp -U 4532 --web 8080`.
DSD-FME decodes what SDR++ demodulates, and retunes SDR++ when you type a
frequency, pick or scan bookmarks, or follow trunked calls (this rigctl path
hasn't been tested from the web page yet). All decoding and its views work:
readouts, slots, activity log, packet data, radios, map, keys, browser audio
and recordings. The spectrum and waterfall (with click-to-tune, ‹ › « » and
auto-tune), the band scan, broadcast FM, the squelch's Auto floor and the RTL
settings in the RF tab need raw IQ samples, which DSD-FME only gets from an
RTL-SDR; SDR++ has its own waterfall, squelch and broadcast FM.
DSD-FME's notes say SDR++ copes with weak signals better than the built-in RTL
demodulator, so this setup is worth a try with an RTL-SDR too.

Instead of TCP, any SDR program's audio can come in through PulseAudio
(`-i pulse`; pick the program's output as DSD-FME's source in pavucontrol, see
[Audio Plumbing](Audio_Plumbing.md)).

## What you can do from the browser

**Spectrum / Waterfall** — real-time FFT of the RTL-SDR IQ stream. Configurable
FFT size (1k–16k), frame rate, averaging and dynamic range. Every frame
averages all the IQ since the one before (FFTs overlapping by half), so a short
burst between two frames still shows. *Average* is the least number of FFTs a
frame averages; it only matters at high frame rates or with large FFTs, when a
frame holds fewer. The RTL hands over its samples a USB transfer at a time, and
the spectrum runs one transfer behind the receiver to keep its frames evenly
spaced: about 0.13 s at the default sample rate, 0.5 s at 0.25 MSPS. The
shaded band around the tuned frequency is the channel the demodulator takes
in (Bandwidth in the RF tab, or 200 kHz with Broadcast FM). Click anywhere on the spectrum or waterfall to
tune the dongle there.

**Tuning** — type a frequency (`851.0125M`, `154987500`, `446M`…) or click the
spectrum. Or tune on the Decode card's frequency readout: click a digit, then
type it or step it with the up and down arrow keys, and the digits after it go
to 0; left and right pick another digit, `.` the first one after the point.
A step past 9 or 0 carries into the digit before it, as on an odometer: up
from 9 gives 0 and adds one there, down from 0 gives 9 and takes one away.
Typing moves on to the next digit, so a whole frequency can be typed from the
left. It tunes once you stop (0.4 s after an arrow, 1.5 s after a typed digit);
Enter tunes at once, Escape undoes the change. **‹ ›** (after ★) tune to the
next signal down or up: the nearest carrier past the one you're on, in 0.3 s
of spectrum taken after the press. Carriers count as the band scan counts
them: narrowband (2.5 to 40 kHz wide) and 8 dB or more over the noise floor,
and a weaker one on the next 6.25 kHz channel still counts. The width floor
keeps out the RTL's own narrow spurs, so an FM carrier that carries nothing
but its CTCSS tone at that moment can be passed over too. The line under
the row gives the carrier's frequency, its level in dB over the noise floor
and its width, or says there is none in view: only the clean part of the
capture is searched, about 150 kHz down and 450 kHz up at the default 1 MSPS.
Presses in a row step on, each once the spectrum shows the last step settled
(about a second). **« »** around them seek: they search the same way, and with
no signal in view they hop a view on (60 % of the span, about 600 kHz at
1 MSPS, overlapping the last by 12.5 kHz) and search that one, so presses in
a row go through the whole spectrum without gaps. A press makes one hop and
stays there when it finds nothing (the line says how far it searched; press
again to go on); with **Until found** on it keeps hopping, about a second a
view, until a signal turns up or the tuner's range ends (24 and 1800 MHz).
The same button again stops a seek, the other one turns it round, and ‹ ›, a
typed frequency or any other tuning stops it too. **Auto-tune** keeps the signal you're on centred: from a
second of spectrum it takes the carrier nearest the tuned frequency, within
7 kHz, and retunes onto its centre when that is 1 kHz or more off. From then
on it only follows that carrier's drift, judged on 5 s of spectrum at a time
(what a carrier sends moves the centre of a single second by about a kHz), so
it stays put when the channel goes quiet instead of moving to another one;
tuning again, by hand or with ‹ ›, starts it over. **Auto-decode** listens on the tuned channel for the frame
syncs of every protocol DSD-FME decodes at once (P25 Phase 1 and 2, DMR,
X2-TDMA, YSF, D-STAR, NXDN48/96, dPMR, M17, ProVoice and EDACS) and switches
the decoder straight to the one it hears, usually within a second, then holds
there — useful once you have fixed onto a signal. Meanwhile it waits on AUTO,
which takes P25 Phase 1, DMR, YSF, D-STAR and X2-TDMA by itself. A sync only
counts once it holds for 2 s at a real frame rate (for M17, with at least 15
frames in 2 s and a third of them passing the LICH check): the short sync words
of NXDN, dPMR and M17 also match by chance on noise or on any other signal over
the squelch, so the listener only takes them four frames in a row, with every
symbol at full deviation, and only while the squelch is open. A decoder whose
sync doesn't hold in 4 s of signal goes back to AUTO and isn't tried again until
you retune; after 4 s of signal with no sync of any kind the channel counts as
analog FM (with Analog on). NXDN and dPMR decode in the polarity the Inverted
toggle sets, M17 only upright: a sync heard the other way round is reported in
the console. The band scan listens the same way on every carrier it finds.

**Bookmarks** — kept on the DSD-FME host (`~/.config/dsd-fme/web_bookmarks.json`,
or the file `--web-bookmarks` names), so every browser sees the same list. A
bookmark has a name, a group, and optionally the decoder and modulation that
clicking it applies. Under its name each row shows when a call was last heard
on it, from the Activity log. The key at the start of a row selects the
bookmark for the **scan**: *Scan* steps through the selected bookmarks by
frequency, from the tuned one up, each with its own decoder (one that keeps the current decoder
gets the one that ran when the scan started), and stops on each active one.
Active is what that decoder plays: a digital sync or, for a decoder that plays
analog FM (Analog, AUTO or Auto-detect with Analog on, or Monitor on), the
channel open over the squelch. An open channel gives a digital decoder the hang
time, at least 1.5 s, to find its sync, or the scan moves on. It keeps
listening *Hang* seconds after the bookmark goes quiet (2 s unless you set
another), and stays as long as the bookmark is active. A bookmark left while it
is still on (*Skip*, or a signal its decoder doesn't take) is passed over until
the scan finds it quiet;
*Hold* keeps the scan on the bookmark until you release it. With an RTL-SDR the
spectrum takes part too. A bookmark only counts as open when its own 6 kHz
stand out there as well, since the RMS squelch also opens on strong carriers
elsewhere in the capture. And the selected bookmarks in the clean part of the
spectrum (from 15 % of the span under the tuned frequency to 45 % over it) are
judged on it without a retune: the quiet ones are passed over, and when all of
them are quiet the receiver stays where it is, so channels within a few hundred
kHz of each other are watched without retuning. A retune and its check take
about 0.75 s at the default sample rate, longer at 0.25 MSPS. With SDR++ over
rigctl, set its squelch: the scan takes audio that isn't silent for an open
channel. Tuning by hand (‹ › « » too), clicking a bookmark, choosing a decoder, Auto-decode,
Auto-tune, the band scan and trunking stop the scan. *Select all* selects
every bookmark the search and group filter show, *Unselect all* unselects them
all; export and import keep the selection. Hang and the band scan's settings
are kept on the host too, in `web_settings.json` next to the bookmark file, so
every browser shows the same ones (Broadcast FM's Stereo and de-emphasis too).

**Analog FM** — while no digital sync is held, the audio the analog monitor
would play is checked for a CTCSS tone, a DCS code and the DTMF ANI some radios
send at key-up (their ID as digits). The Decode readout then shows them in its
*Tone* row (e.g. `DCS 023N, ANI 1234`), and each analog transmission becomes a
call in the Activity log with its tone and ANI (the ANI also lists the radio
under Radios). A tone or code is a sure sign of analog: Auto-decode then calls
the channel analog at once, and the band scan bookmarks the carrier as "Analog
FM CTCSS 100.0" with the Analog decoder. Carriers with no tone and no digital
sync in 3 s of signal, which could as well be paging or a digital mode DSD-FME
doesn't decode, are skipped. A toned carrier with one at least 12 dB stronger
within 40 kHz is left for a later pass, since what is heard on it may be that
neighbour leaking in. An untoned
transmission gets an Activity item only when the monitor plays it for 2 s and
it sounds like speech, so noise over a low squelch doesn't fill the log.
The DTMF high group goes up to 1633 Hz: keep the RTL bandwidth at 6 kHz or more.

**Broadcast FM** — the decoder *Broadcast FM (WFM)* plays FM radio stations
(88–108 MHz) in the browser, in stereo; the sound carrier of an analog TV
channel plays too, quieter, since it deviates less. The demodulator the other
decoders use takes 24 kHz at most, so this one is separate: it works on the
RTL's raw IQ (`-i rtl` or `-i rtltcp`; with other inputs the line under the
Decoder menu says so) and takes 200 kHz around the tuned frequency, the
shaded band on the spectrum. Stereo plays while the station sends its 19 kHz
pilot. The top bar's lamp and the Decode readout's *Audio* row then say
*Stereo*; with no pilot, or a signal too weak to hold it, it plays mono, which
hisses less. In the Decoder tab, *Stereo* off always plays mono and halves
the traffic to the browser (96 kB/s instead of 192). The de-emphasis has to
match where the station is: 50 µs in most of the world, 75 µs in the Americas
and South Korea (the wrong one makes the treble a little dull or harsh). Both
settings are kept on the host with the scans', in `web_settings.json`. The
Level meter shows the audio's peak. There is no squelch, the audio only goes
to browsers with Audio on (not to the host's speakers or the recordings), and
the narrowband decoder's own audio is muted meanwhile. Auto-tune pauses, since
a station's centre moves with its audio and every retune would break the
sound. Bookmarks can carry this decoder like any other. Any capture rate
works; on a laptop i5 it takes about 5 % of one core at the default 1 MSPS
and 7 % at 3.2 MSPS.

The Decode card's system box then shows the station's **RDS**, the data
broadcasters send on a 57 kHz subcarrier, and the Decode readout's *System* row
shows the station's name. Under *Station*: its name, radio text, programme type
(and its own name for it, when it sends one), whether it carries traffic
information and a traffic announcement is on now, music or speech, and the clock
time it sends once a minute (local, with its UTC offset). Under *Reception*: the
stereo pilot's level, the share of the last 50 RDS blocks that came through
intact, the de-emphasis, the PI code (the station's identity, with its extended
country code) and the other frequencies the station lists for itself. Many
stations scroll or page longer text through the 8 characters meant for their
name; the name shown is what the station keeps coming back to (a page that
stays, or the text its pages repeat), usually found within a few seconds, and
until then the page on air. Anything else it scrolls through them, such as a
song title, shows under the name as *Scrolling*. The
programme types are named as Europe's RDS lists them; North American stations
(RBDS) number some of them differently. RDS needs a stronger signal than the
audio: a station can play clean stereo and still show no RDS. Damaged blocks
with one or two wrong bits are corrected while most come through, but the name,
the radio text, the clock and the frequencies are only taken from blocks that
came through intact, so a weak station fills them in slowly instead of wrongly.
Retuning clears all of it.

**Decode** — pick the decoder class (AUTO, TDMA trunk, P25 P1/P2, DMR, NXDN,
dPMR, YSF, D-STAR, M17, ProVoice, EDACS, analog FM, broadcast FM), modulation, signal inversion, TDMA
slot on/off, digital/analog gain and the audio filters. Live call info is shown
per slot (TG/SRC, group/private, burst type, errors, ENC alg/key, talker alias,
GPS), plus site/system context (P25 WACN/SYS/NAC/RFSS/SITE, DMR colour code and
branding, the timeslot in DMR direct mode when the radios use one, NXDN RAN/cipher) and the event history. The talker alias shows on
the slot's *Alias* line while the talker is on air: DMR's (Tait's too),
NXDN's, and the P25 aliases of Motorola and L3Harris radios, which the
calls in the activity log and the radios list also get.

The P25 site box also lists the packet data channel the control channel
announces, with its access: *with or without a grant* when radios may go
there on their own as well as after asking (autonomous and requested access),
*after a grant* or *without a grant* when only one is allowed. Tuned straight
to a voice or data channel, where no control channel is heard, the box fills
in the site from the channel's link control (system, RFSS, site, control
channel, and the WACN when the channel sends it); the control channel's
frequency shows once its channel plan is known.

**Map** — the Map button opens the radio map: the radios that sent a position
(GPS, LRRP), on OpenStreetMap's streets or, with *Satellite*, on Esri's World
Imagery. Radios on air pulse and, with *Follow on air*, come into view; *Fit
all* zooms to every located radio. Close in, where Esri has no imagery at that
zoom level, the map enlarges the closest level it has. The layer is kept on
the host with the scans' settings, in `web_settings.json`. The tiles come
straight from openstreetmap.org or arcgisonline.com to the browser, so those
servers see which area is shown; offline the radios still show on a dark
background with the scale bar.

**RF** — RTL gain / PPM / sample volume / bandwidth / sample rate, the RMS
squelch, and the RIGCTL SetMod bandwidth (which has no command line option any more:
`-B` now imports a P25 bandplan). The squelch gates NXDN, dPMR and M17
sync, the analog monitor, the band scan and the bookmark scan. **Auto floor**, on by default with an RTL-SDR,
keeps it a margin (+4 dB unless you pick another) over the noise floor measured
across the whole spectrum, so it follows retunes (each hop of the bookmark scan
too), gain and AGC changes, and holds on a
channel that never goes quiet. A squelch given on the command line
(`-i rtl:…:sq`) starts with Auto floor off. Off, the level stays where you put
it: step it with the box's arrows (applied as you go), type one and press *Set*
or Enter, or press *Channel floor* to take the tuned frequency's own quiet level
plus the margin. The margin goes from 0 dB (right at the floor) to +20 dB.

**Trunk** — enable trunking or the conventional scanner, toggle tuning of
group/private/data/encrypted calls, allow-list mode, hang time, TG hold, return
to control channel, manual channel cycle. Paste a channel-map CSV, a group CSV,
a P25 bandplan CSV or a scanner frequency list and apply it live. The group list
holds 65,535 entries.

A P25 system sends its channel plan by itself, as channel identifiers. For one
that doesn't, or sends a wrong one, import a *P25 bandplan*, the CSV the `-B`
option takes: a header line, then `identifier,base frequency in Hz,spacing in
Hz,FDMA or TDMA` per line (see `examples/p25_bandplan.csv`). While one is
imported, the P25 site box says *Channel plan (imported)* and the system's own
identifiers are ignored, on every system you tune to; *Use the system's* drops
it. *Current plan* fills the box with the plan in use, to copy and keep.

Data grants for packet data control (NSAPI 0) carry no user data, so the decoder
doesn't follow them; the activity log says so.

**Keys** — enter keys for the encryption schemes DSD-FME supports (DMR Basic
Privacy, NXDN/dPMR scrambler, RC4/DES, AES-128/256, Hytera, the TYT/Retevis/
Baofeng/Anytone/Kenwood/Connect-Systems/Vertex/Auctus vendor modes, straight
XOR, MOTOTRBO RAS, Hytera over-the-air signalling encryption) or import a key-list
CSV. In a hex key list, Hytera Basic and Enhanced encrypted data packets find
their key by the key id in their data header, ahead of a key entered by hand.
P25 encrypted packets do the same, and the activity log shows what they carry
once their key is loaded. P25 over-the-air rekeying (OTAR) messages are named
there with their sender and receiver. If the list holds the key encryption key
(KEK) a rekey names, the decoder opens the keys it brings, uses them like the
list's own, and adds them to that list's file in the WAV folder; the log gives
their key ids and whether they opened, never the keys (the terminal prints
them).
*AES-128/256, Kirisun* takes the key of any Kirisun cipher, and *DES* also
opens encrypted ProVoice. *Clear all keys* empties the key list too.
Keys are applied to the running decoder; only decode traffic you are
authorised to. The DMR box of the system picture shows *Access: Restricted
(RAS)* once the repeater is seen using Restricted Access, and the Hytera OTA
setting while it is on.
The Hytera OTA check (`0:0`, no key) doesn't detect OTA encryption, which
would look the same as a bad signal: it makes the decoder treat the system as
OTA-encrypted. CSBKs, PI headers and data headers are dropped, calls show under
pseudo TG 8686868 with a stand-in radio ID that stays the same for each radio,
and late entry is searched for the IV of a DMRA RC4 or AES-256 call. Turn it on
only for systems you know are OTA-encrypted, and not on control channels you
trunk from.

**Auto-find BP key** (key brute-force) — DMR Basic Privacy uses a 1-byte key
number (a 256-entry space), so it can be searched. Enable *Auto-find BP key*
and play some encrypted BP voice: DSD-FME buffers the ciphered AMBE codewords,
then tries every key offline and scores each by the MBE voice-decode error rate
(the Golay-protected part of the codeword only passes FEC when the keystream is
right). It locks the key only on a clear, well-separated winner and shows the
number it found so you can save it. This works **only** for Basic Privacy —
strong ciphers (AES, DES, RC4) and the larger scrambler key spaces are not
brute-forceable and are deliberately excluded.

**Audio** — click **🔊 Audio** to stream the decoded voice (and the analog
monitor, when enabled) to the browser via the Web Audio API. Independent of the
PulseAudio / UDP / WAV outputs, which keep working as usual.

**Call recordings** — with *Record calls* on (in the Activity bar and the REC
tab; on by default), every call is recorded as the browser would play it, after
the decoder's gain, high-pass filter and mutes, whether a browser listens or
not. Open a call in the Activity log for a small player; *Keep* copies its
recording into the WAV folder. Recordings sit in a temporary folder
(`$TMPDIR/dsd-fme-web-rec-*`, else `/tmp`) that is removed when DSD-FME exits;
past 256 MB the oldest go first. A call muted by encryption without a key, the
block list or a talkgroup hold records nothing. With `-o null`, P25 Phase 1,
NXDN, dPMR and some YSF modes send the browser no voice, so their calls record
nothing either.

**REC** — the recording toggles: *Record calls*, and *Per-call WAV*, DSD-FME's
own recorder (`-P`), which writes one file per call into the WAV folder.
*Open recordings* lists the temporary recordings, the kept ones and the
per-call WAV files with their date, duration, frequency, protocol and timeslot,
talkgroup and radio, talker alias, GPS, encryption, system ids, file name and
size. Each can be played, downloaded or deleted (from the WAV folder too), and
the list filtered and sorted by date, duration or frequency. A kept recording
has its call's details in a `.json` file next to it. New per-call WAV files get
one as well, matched to their call in the Activity log; those that don't match
show what their file name holds.

## Security notes

* The server binds to `127.0.0.1` by default, so it is only reachable from the
  same machine unless you pass a different bind address.
* Exposing it on a network (`0.0.0.0`) with no password gives anyone on that
  network full control of the decoder and read access to your recordings. Use
  `--web-pass` (and ideally a reverse proxy with TLS) if you do.
* The browser `Origin` is checked on the WebSocket upgrade to block cross-site
  connections, and downloads are confined to the per-call WAV directory.

## Developing the UI

The UI lives in `web/` (`index.html`, `app.js`). It is embedded into the binary
at build time via `src/dsd_web_assets.c`, which is generated by
`tools/gen_web_assets.py`. After editing `web/`, regenerate it with:

```
make web_assets    # or: python3 tools/gen_web_assets.py web src/dsd_web_assets.c
```

or just run with `--web-root ./web` to serve the files directly off disk while
iterating.
