# atscrx — ATSC 1.0 and ATSC 3.0 television for macOS and the Airspy Mini

Two programs share one software receiver for US broadcast television:

* **ATSC TV** (`ATSC TV.app`) is a television viewer: channel scan, live TV with pause
  and rewind, program guide, recording and playback, captions, audio tracks, a signal
  meter, and a diagnostics window that shows the receiver layer by layer (spectrum and
  waterfall, equalizer echoes, constellations, L1 signalling, PIDs, IP flows, ROUTE,
  the player, the log). It plays ATSC 1.0 and ATSC 3.0 channels.
  [Jump to the app.](#atsc-tv-the-viewer)
* **atscrx** is the command-line receiver underneath. It tunes an Airspy Mini (or reads
  IQ recordings) and decodes:
  * **ATSC 1.0 (8-VSB, A/53).** You get the full 19.39 Mb/s MPEG-2 transport stream. Pipe
    it to VLC, ffplay or mpv, send it over UDP, or record it. The PSIP channel names
    (TVCT) and the programs are listed as they are found.
  * **ATSC 3.0 (OFDM, A/321 / A/322 / A/330 / A/331)**, down to the IP layer:
    * every decoded IP packet goes to a pcap file and/or is re-sent as UDP;
    * the service list (LLS/SLT) is printed;
    * ROUTE objects (signalling, MPD, DASH init and media segments) are written to files
      (`--route-dir`);
    * MPEG-2 TS carried directly in ALP is written like ATSC 1.0 output.

  `-s auto`, the default, tells the two standards apart by looking for the 8-VSB pilot.

## Status

**Read this first.** No real Airspy or real off-air signal was available while this
receiver was written. Everything below was checked against synthetic signals only:

* **ATSC 1.0** was checked against GNU Radio's gr-dtv transmitter, which is independent of
  this code (`tools/gen_atsc1_gr.py`). The test channel resampled the signal to the Airspy
  rates and added carrier offset, sample-clock error, multipath and noise
  (`tools/chansim.py`). Output was bit-exact for:
  * 30 dB SNR at 10 MS/s;
  * 25 dB at 6 MS/s with −3 kHz carrier offset and −12 ppm clock error;
  * three echoes including a pre-echo, at 22 dB;
  * a combined case: 6 MS/s, start in mid-stream, multipath, 20 dB, +4.2 kHz, −20 ppm.

  At 16 dB SNR about 0.1 % of packets were lost in steady state.
* **ATSC 3.0** was checked with `atsc3gen`, the test transmitter in `tools/`. It is a port
  of the gr-atsc3 transmitter (Ron Economos) and uses the same constellation, LDPC,
  interleaver and pilot tables. The unit tests compare cell counts, tables and the
  frequency interleaver with gr-atsc3's reference values.

  Bit-exact through the channel simulator (10 MS/s, carrier offsets up to ±9 kHz, clock
  error, an echo, noise):

  | Area | Configurations checked |
  |---|---|
  | FFT sizes | 8K, 16K, 32K |
  | Constellations | QPSK, 16-QAM, 64-QAM, 256-QAM, 1024-QAM, 4096-QAM NUCs |
  | FEC | 16K and 64K LDPC, BCH and CRC outer codes |
  | Time interleaving | none, CTI, HTI |
  | Framing | 1 to 3 preamble symbols, L1-Basic modes 1–3, L1-Detail modes 1–5, subframe boundary symbols, two subframes with different FFT sizes (8K + 16K) |
  | Other | PAPR tone reservation, two PLPs, LDM (core QPSK + enhanced 64/256-QAM, 4–5 dB) |
  | Link layer | baseband packet padding, ALP single / concatenated / segmented packets, resynchronisation on the packet pointer, IPv4 fragments |
  | Signalling | LLS: SLT plain or only inside a SignedMultiTable, several LLS groups; ROUTE: signed SLS envelopes (multipart/signed), `afdt:fileTemplate`, entity mode |

  With 256-QAM 9/15 (64K LDPC), error-free reception needs about 17.8 dB of white-noise
  SNR.

  These tests run this receiver against my own reading of the standard, so a mistake that
  gr-atsc3 and this code share would not show up. **The first real broadcast is the real
  test.** Please report what you see; `-v` and an IQ recording (`--record`) help.

  **0.4.2: the first real broadcasts.** On real stations up to 0.4.1, every ATSC 3.0
  channel locked and decoded FEC blocks but ended with "no service list". There were
  three reasons; none showed up in the earlier tests because the test generator sent
  neither feature:
  * A/331 now requires the LLS tables to be sent inside a **SignedMultiTable** (LLS
    table id 0xFE); the plain SLT is optional. 0.4.1 only read the plain one.
  * **ALP concatenation** was misread (one 12-bit length too many), and the parser never
    resynchronised on the baseband packet pointer, so one concatenated packet silenced a
    PLP for good.
  * The **S-TSID template attribute** is `afdt:fileTemplate`; 0.4.1 looked for
    `FileTemplate`, and it did not unwrap signed (multipart/signed) SLS envelopes.

  The cell counts of three Washington, DC stations (from RabbitEars captures: an 8K LDM
  station, an 8K station with reduced carriers and no time interleaving, and an 8K + 16K
  two-subframe multiplex) match this receiver's frame layout exactly where the PLP fills
  the subframe, and test signals built to their parameters decode bit-exact
  (`tests/run_atsc3_e2e.sh`).

  **0.5.0: MMT services.** Some stations send services with MMT (MPEG Media Transport)
  instead of ROUTE/DASH; WJLA's 7.1 in Washington is one. These now play in the app and
  the command line writes them out (see [MMT](#mmt-services)). Each MPU is rebuilt into a
  plain fragmented-MP4 fragment, timed from the MPU timestamps of the MPT. It was checked
  against:
  * three short real captures of an ATEME MMT encoder (four services, one of them
    WJLA's 24/7 channel; 2019, from the libatsc3 project): every MPU that is complete in
    the captures is rebuilt, decodes without errors and keeps the encoder's A/V offset,
    and the app plays them;
  * test streams from `tools/make_atsc3_pcap.py --mmt` in two packaging styles (with and
    without the MMT hint track, metadata before or after the samples, aggregated and
    fragmented MFUs, the MPT in subset tables or a PA message, signed and gzipped
    signalling, an asset in a second MMTP session, real AC-4): every sample comes out
    bit-identical to the DASH segments it was packaged from, with the same timestamps
    up to a constant;
  * unit tests (`build/a3mmttest`): losses, lost metadata, late or repeated packets,
    several movie fragments per MPU, other fragment-offset conventions, timestamp jumps
    (a looping source), and fuzzing under AddressSanitizer/UBSan.

  The packager a station uses today may package differently from these (WJLA's
  package id now points to Triveni rather than ATEME); please report what you see,
  ideally with a pcap (`--pcap`). An MMT service that is also encrypted (A3SA) still
  cannot be played; the app says so.

These parts are **not** supported:

| Standard | Not supported |
|---|---|
| ATSC 1.0 | Nothing specific is missing. |
| ATSC 3.0 | LDM enhanced layers that cover only part of their core PLP, MIMO, MISO, channel bonding, inter-subframe HTI, FLM 0 (time-aligned frames), L1-Detail segmentation and additional parity, header-compressed IP (ROHC), checking signatures (signed tables are read, signatures are not verified). MMT: AL-FEC repair packets (ignored), MMTP header compression, non-timed MPUs, MMTP version 0. |

**The viewer** was developed and tested on Linux (gcc and clang, software OpenGL under
Xvfb) with the virtual tuner: generated ATSC 1.0 multiplexes as TS and as IQ through the
whole demodulator, ATSC 3.0 as IQ (scan) and as ROUTE/DASH and MMT pcaps (playback,
audio tracks, DRM and AC-4 handling, a looping source), plus scans, the guide, pause and rewind, recording,
scheduled recording and playback. It also compiles against libc++ (as on macOS).

**It has not been built on a Mac yet.** The macOS-specific parts (Retina scaling, the
app bundle, VideoToolbox decoding through mpv) follow the standard SDL2/libmpv setup but
are untested. The [standalone-app script](#the-standalone-app-apple-silicon) was
dry-run with the macOS tools mocked; its library bundler ran against the real Homebrew
arm64 libraries (mpv and its 50-odd dependencies, sdl2-compat, SDL3, libairspy) using
LLVM's Mach-O tools. Please report build problems.

**AC-4 audio** (ATSC 3.0) is decoded by Librempeg's AC-4 decoder, built into the app
through a small FFmpeg-compatibility layer. On four off-air ATSC 3.0 sample captures (seven
AC-4 streams: 5.1 and stereo, one with a damaged A-SPX frame, plus a 3½-minute stereo
music file) its output matches Librempeg's own build to within float rounding (131 dB),
from the start of a stream and from the middle. The app's path was checked against the
same reference: live sound through mpv (after the volume setting, 16-bit), recordings
(FLAC, bit-exact writer), and playback of recordings. The decoder also ran under
AddressSanitizer/UBSan and a fuzzer, which found a few ways a damaged frame could
index past the decoder's A-SPX arrays or overflow a shift; such frames are now rejected
(see [License](#license)). If a channel's AC-4 cannot be decoded at all, the picture
plays without sound and the app says so; frames lost in the middle of playback become
silence, so sound and picture stay in step. It decodes at 7–25× real time on one core of the
test VM.

## Building on macOS

### The standalone app (Apple silicon)

One script builds `ATSC TV.app` with everything it needs inside it:

```sh
cd atscrx-0.4.2
tools/macos/build_app.sh          # or: tools/macos/build_app.sh --install
open dist                         # drag "ATSC TV" to Applications
```

It needs [Homebrew](https://brew.sh) and the Xcode Command Line Tools (it offers to
install the tools if they are missing). Then it:

1. installs whatever is missing of `cmake pkgconf sdl2 mpv airspy` with Homebrew (`sdl2`
   is Homebrew's name for sdl2-compat, SDL2 running on SDL3);
2. builds the app and the `atscrx` command-line receiver for Apple silicon (M1 and later);
3. copies every library they use (libmpv, FFmpeg, SDL, libairspy, libusb and their
   dependencies, about 55 files and 70 MB) into `ATSC TV.app/Contents/Frameworks`,
   points the binaries at those copies, and signs the app (ad hoc);
4. checks the result: every library resolves inside the app or macOS, the app's
   `--check` starts SDL and libmpv and finds the decoders ATSC needs, nothing is loaded
   from Homebrew (`DYLD_PRINT_LIBRARIES`), and the app opens its window for a few
   seconds and takes a picture of it;
5. leaves `dist/ATSC TV.app` and `dist/ATSC-TV-<version>-macos-arm64.zip`.

The first run takes a while if Homebrew has to install mpv and its dependencies; after
that a build takes a minute or two.

| Option | Effect |
|---|---|
| `--no-ac4` | leave out the AC-4 decoder (ATSC 3.0 channels with AC-4 then play without sound) |
| `--install` | copy the app to `/Applications` |
| `--dmg` | also make a disk image |
| `--no-brew` | don't install anything with Homebrew; stop if something is missing |
| `--clean` | start from an empty build directory |

`atscrx` is inside the app too: `"/Applications/ATSC TV.app/Contents/MacOS/atscrx" -h`.

#### Copying the app to another Mac

The app runs on Apple silicon Macs with the same or a newer macOS than the one that
built it (Homebrew's libraries are built for that version); Homebrew is not needed. It
is signed ad hoc, not by a registered developer, so a copy that arrives by download,
AirDrop or mail is blocked the first time:

* open it once, then go to System Settings → Privacy & Security and click **Open Anyway**
  (on macOS 14 and earlier, Control-click the app and choose Open), or
* clear the download flag in Terminal: `xattr -dr com.apple.quarantine "/Applications/ATSC TV.app"`.

A copy you built yourself opens normally. If you share the app, share this source with
it (GPL); the bundled libraries are under their own licenses (see [License](#license)).

### Building by hand

```sh
xcode-select --install                             # compilers, if not installed yet
brew install cmake pkgconf airspy sdl2 mpv         # airspy = libairspy + airspy_info etc.
cmake -S . -B build
cmake --build build -j
./build/a3test                                     # ATSC 3.0 self tests (a few seconds)
open "build/ATSC TV.app"                           # the viewer
sudo cmake --install build                         # optional: atscrx to /usr/local/bin,
                                                   # ATSC TV.app to /Applications
```

* The viewer is built when SDL2 and libmpv are found (`-DATSCRX_BUILD_APP=OFF` skips it).
  The command-line receiver needs neither.
* An app built this way uses Homebrew's libraries where they are installed, so it only
  runs on the Mac that built it; `tools/macos/build_app.sh` makes one that runs anywhere.
* `-DATSCRX_AC4=OFF` leaves out the AC-4 decoder.
* On Apple silicon the build uses Accelerate (vDSP) for the FFTs and `-mcpu=native`. On
  Intel Macs it uses `-march=native`.
* Pass `-DATSCRX_NATIVE=OFF` to build binaries that run on other Macs.
* Without libairspy it still builds, with file input only (and the app's virtual tuner).
* It also builds on Linux with gcc or clang
  (`apt install libairspy-dev zlib1g-dev libsdl2-dev libmpv-dev`).
* `"ATSC TV.app/Contents/MacOS/ATSC TV" --check` lists the versions of SDL, libmpv,
  FFmpeg and libairspy the app is using, and whether an Airspy is connected.

Check that macOS sees the receiver with `airspy_info`.

## ATSC TV: the viewer

### First run

1. Connect the Airspy Mini and an antenna, and open **ATSC TV**.
2. Press **Scan for channels**. The scan visits RF channels 2–36 (a couple of minutes)
   and keeps what it finds, ATSC 1.0 and ATSC 3.0 alike. To scan again later, use
   Settings → Channels → Scan for channels, or Scan... in the diagnostics window (D).
3. It starts on the first channel. Changing between channels on the same RF channel
   (27.1 → 27.2) is quick; another RF channel takes a second or two longer, and ATSC 3.0
   waits for the start of the next media segment (usually 1–2 seconds).

If nothing is found, inspect a known RF channel in the diagnostics window (D, then RF
channel → Inspect) and adjust the gain while you watch the spectrum; see
[Diagnostics](#diagnostics-d) and [Airspy Mini notes](#airspy-mini-notes).

### Scanning again

The scan window has three modes:

* **All RF channels in a range** (2–36 by default; presets for VHF, UHF and 2–69).
* **Only the RF channels in my list**: refreshes the names and subchannels of the
  stations you already have, in a few seconds each.
* **One RF channel.** The diagnostics window also has **Rescan RF n** for the channel
  you are on.

You choose what happens when an RF channel turns up nothing: remove its channels (right
after a repack or when a station has left), or keep them (a station that is off the air
for the moment, or a weak one that comes and goes). Channels on RF channels the scan
does not visit are never touched. Every RF channel visited gets a row in the results:
what was found or why nothing was (no signal; a pilot or bootstrap without lock; a
signal without a channel list), SNR, input level and how long it took, with **Watch**
and **Inspect** buttons. At the end the scan says how many channels were added to and
removed from your list. Channels that cannot play here are marked: (DRM) for encrypted
services, (internet) for services that need broadband.

An ATSC 3.0 RF channel takes longer: the scan waits until every LLS group on it (each
broadcaster sharing the channel sends its own service list) has been heard, up to 15
seconds while FEC blocks decode. "ATSC 3.0, no service list" means the physical layer
worked but no usable SLT arrived; the diagnostics window's Overview and Stream tabs
then show which LLS tables did arrive and what was wrong with them.

### Watching

| Key | Action |
|---|---|
| Up / Down, PgUp / PgDn | Channel up / down |
| 0–9 and `.` | Enter a channel number (27.1), Enter to tune |
| Backspace or P | Previous channel |
| L or Tab | Channel list (`*` marks a favorite) |
| G | Program guide |
| I or Enter | Program info (the banner) |
| Space | Pause / play |
| Left / Right | Back 10 s / forward 30 s (live TV and recordings) |
| End | Back to live |
| C | Closed captions on / off |
| A | Next audio track (languages, descriptive audio) |
| `[` `]`, Cmd + Up / Down, wheel | Volume |
| M | Mute |
| R | Record now / stop recording |
| O | Recordings and schedule |
| S | Signal meter |
| D | Diagnostics window |
| Z | Aspect ratio (auto, 16:9, 4:3) |
| F or double-click | Full screen |
| Cmd + = / Cmd + − / Cmd + 0 | Interface larger / smaller / automatic size |
| Cmd + , | Settings |
| H or ? | Keyboard help |
| Esc | Close a panel / leave full screen / back to live TV |

Moving the mouse shows a toolbar with the common controls.

**Interface size.** The interface grows with the window, more slowly than the window does:
on a 14-inch MacBook Pro at its default resolution (looks like 1512 × 982) the body text is
about 17 points full screen and 15 in the default window, and the diagnostics window uses
smaller text. Every panel fits down to the smallest window (800 × 500 points) and scrolls
where it needs to. Cmd + = and Cmd + − change the size in 5 % steps (60–200 %), Cmd + 0
goes back to automatic; the same setting is under Settings → Picture & sound → Interface
size. Text is drawn at the display's full resolution on Retina screens.

**Pause and rewind.** Live TV keeps recording into a pause buffer while you watch
(Settings → Picture & sound; 10 minutes by default, kept on disk in
`~/Library/Caches/ATSC TV` and freed when you change channels or quit). The banner shows
LIVE, or how far behind live you are.

**Guide.** The guide comes from the stations' PSIP event tables (at least the next 12
hours; many stations send several days) and fills in for each RF channel while you watch
it and during scans. Arrows move, Enter shows details, R records the selected program
(or schedules it if it has not started).

**Recording.** R records the channel you are watching. Scheduled recordings start a
minute early and run two minutes over (Settings → Recording), and tune the channel by
themselves; while one runs you can only watch channels on the same RF channel, since
there is one tuner. Recordings go to `~/Movies/ATSC TV`:

* ATSC 1.0: the program's MPEG-2 transport stream (`.ts`), with all its audio tracks and
  captions.
* ATSC 3.0: the DASH video (`.mp4`) and the preferred audio track (`.audio.mp4`) next to
  it. The app plays them together; for other players, combine them with
  `ffmpeg -i x.mp4 -i x.audio.mp4 -c copy x.mkv`. When that audio is AC-4 and the app
  has the decoder, it also writes the decoded sound (`.audio.mka`, FLAC), which it plays
  instead and which any player can use: `ffmpeg -i x.mp4 -i x.audio.mka -c copy x.mkv`.

Recordings (O) lists the files and the schedule: Enter plays, Delete deletes (press
twice), Left / Right switches between the two lists.

### Diagnostics (D)

D (or Diagnostics in the toolbar) opens a window that stays up while you watch: move
it, resize it, make it more or less see-through, and it comes back where you left it.
Collecting the extra data costs a little CPU, so it only happens while the window is
open. **Freeze** stops the updates to look at a moment closely; **Copy report** and
**Save report** (to the Desktop) put everything in the tabs into a text file for notes
or a bug report.

* **Overview.** The chain from antenna to picture as a row of lights: for ATSC 1.0
  input level → pilot → segment sync → field sync → error correction → transport stream
  → PSIP → playing; for ATSC 3.0 input → bootstrap → L1 signalling → PLP decoding → link layer (ALP)
  → IP → service list → ROUTE signalling → media → playing. Hover a light for the numbers
  behind it. Below: SNR, carrier and clock offsets, packet and error counts, and four
  minutes of SNR, errors per second, input level and multiplex rate.
* **RF.** The input spectrum with the channel edges, the neighbouring RF channels and
  the ATSC 1.0 pilot marked, peak hold, a waterfall, and the input statistics (RMS and
  peak level, clipping, DC offset, channel power against the noise floor outside the
  channel). The gain can be changed here while you watch the effect.
* **Demodulator.** ATSC 1.0: lock states, equalizer SNR and mean square error, pilot
  level, symbol clock, sync losses, Reed-Solomon counts; the equalizer taps drawn as an
  echo profile (delay in µs and metres of extra path) with a list of the strongest
  echoes; a histogram of the equalized symbols (eight peaks when reception is clean) and
  a slicer view. ATSC 3.0: frames and L1 failures; every PLP with its modulation, code
  rate, FEC, interleaver, block errors, LDPC iterations, MER and decoded rate (LDM core
  and enhanced layers marked; PLPs that are signalled but not decoded say why); the link
  layer of each PLP (baseband packets, padding, ALP packet types, concatenation and
  segmentation, resynchronisations) and its link mapping table; the
  constellation of each PLP over the ideal (non-uniform) points; the channel's
  frequency response and delay profile against the guard interval; and the bootstrap,
  L1-Basic and L1-Detail fields in words.
* **Stream.** ATSC 1.0: every PID with its rate, share, continuity errors, transport
  errors and what it is (from the PAT, PMTs and PSIP), the virtual channel table and the
  programs. ATSC 3.0: every UDP flow, the LLS tables received (plain or signed, group,
  version) with the SLT and SystemTime documents themselves, the SLT services (ROUTE or
  MMTP, DRM and internet-only marked), and for the service you watch: with ROUTE the
  object counters (objects, repeats, abandoned objects) and each DASH component; with
  MMT the package, the MMTP and signalling counters, and every asset (packet_id, asset
  id, codec, language, MPUs complete / partial / dropped, lost packets, how its timeline
  is set, position); and the AC-4 decoder's state.
* **Player.** mpv's view: codecs, sizes, colour parameters, frame rates, dropped and
  delayed frames, A/V sync, bit rates, cache, versions, tracks.
* **Log.** Messages from the receiver, mpv and the app, filtered by level, source or
  text, with how much detail each records.

**Inspecting an RF channel.** RF channel → **Inspect** (in the Overview and RF tabs, or
**Inspect** next to a scan result) tunes an RF channel without playing anything, whether
or not it is in your channel list: everything above works on it. Up / Down step to the
next RF channel, digits and Enter go to one, Esc goes back to TV. This is the mode for
aiming an antenna: watch the spectrum, the input level and the SNR history while you
turn it.

### ATSC 3.0 in the app

* Unencrypted ROUTE/DASH services play: HEVC video, and every audio adaptation set
  becomes an audio track (A switches; the preferred language is set in Settings →
  Picture & sound).
* **MMT services** play the same way: the video asset, and every audio asset as an
  audio track (languages from the audio stream properties the station sends, when it
  does). See [MMT services](#mmt-services).
* **AC-4 audio** (what US stations usually send, see
  [below](#atsc-30-what-you-can-and-cannot-watch)) is decoded by the app itself, when it is
  built with the AC-4 decoder (FFmpeg has none). The decoder handles channel-based audio
  (stereo, 5.1, 7.1.4); object-based (immersive, "IMS") presentations are not supported.
  When there is no sound to play the picture plays without it and the app says why.
  The banner shows AC-4 for these channels.
* **Encrypted (A3SA DRM) services** are recognized from the SLT and the MPD; the app
  says so instead of trying to play them.
* Services that need an internet connection are listed with a mark (INTERNET) and the
  app says why it cannot play them.
* **LDM:** when a station puts a service in the enhanced layer of a layered-division
  multiplex, the app decodes the core layer, cancels it, and decodes the enhanced layer.
* The ATSC 3.0 program guide (A/332 ESG) is not decoded yet: those channels show
  "No program information".
* IMSC1 (TTML) caption tracks, the ATSC 3.0 caption format, are not shown yet.

### Settings and files

* Settings, channels, guide and schedule: `~/Library/Application Support/ATSC TV`
  (JSON files; delete the folder to start over).
* Recordings: `~/Movies/ATSC TV` (Settings → Recording).
* Pause buffer: `~/Library/Caches/ATSC TV`.

### Trying it without a receiver: the virtual tuner

`--virtual DIR` (or Settings → Tuner → Virtual tuner folder) replaces the Airspy with
files named after RF channels, which the scan then finds like stations:

| File | Played as |
|---|---|
| `rf27.ts` | an ATSC 1.0 multiplex (transport stream replayed at 19.39 Mb/s) |
| `rf31.cs16` / `rf31.cf32` | IQ at 10 MS/s through the full demodulator (as `atscrx --record` writes) |
| `rf31_6M.cs16` | IQ at 6 MS/s |
| `rf35.pcap` | ATSC 3.0 IP traffic, with its timing (as `atscrx --pcap` writes; Ethernet captures work too) |

```sh
mkdir -p vt
python3 tools/make_psip_ts.py vt/rf27.ts --station N8HM --major 27 --seconds 60
python3 tools/make_atsc3_pcap.py vt/rf35.pcap --major 35 --seconds 60
open "build/ATSC TV.app" --args --virtual "$PWD/vt"
```

`make_psip_ts.py` makes a two-program ATSC 1.0 multiplex with PSIP (channels, a guide with
ratings and caption flags, English and Spanish audio). `make_atsc3_pcap.py` makes an ATSC
3.0 broadcast with three services: HEVC with English and Spanish audio, a DRM-protected
one, and one with AC-4 audio; `--mmt` adds two services sent with MMT. Both need ffmpeg
(with libx265 for the ATSC 3.0 one). Real captures work too: a pcap of a station's IP
traffic (Ethernet or raw IP) can be dropped in as `rf<N>.pcap`.
The files loop, so the clock in the picture jumps back at the end of each pass.

The AC-4 service carries AAC labelled as AC-4 (enough to test what happens without a
decoder) unless you give it real AC-4: `--ac4-from capture.ts` takes the AC-4 frames from
a transport-stream recording that has them (sample ATSC 3.0 captures often do) and
packages them as DASH.

### Limitations

* One tuner: watching and recording share it (other subchannels of the same RF channel
  stay available).
* Huffman-compressed PSIP text (rare) is not decoded.
* The app needs OpenGL; under a software renderer it switches to simpler video scaling.

## Command line: quick start

```sh
# ATSC 1.0: watch RF channel 27 in VLC (or: | ffplay -  /  | mpv -)
atscrx -c 27 -o - | vlc -

# ...or stream it to a player on this or another machine
atscrx -c 27 -o udp://127.0.0.1:1234       # then: vlc udp://@:1234

# record the transport stream, and/or the raw IQ for later
atscrx -c 27 -o ch27.ts --record ch27.cs16

# ATSC 3.0: list services, keep all IP traffic, and write the services out
# (ROUTE: DASH segments; MMT: one MP4 file per asset)
atscrx -c 32 -s atsc3 --pcap ch32.pcap --route-dir ch32/

# the same from a pcap of ATSC 3.0 IP traffic (written by --pcap, or captured elsewhere)
atscrx --ip-input ch32.pcap --route-dir ch32/

# re-send the station's UDP traffic to its original multicast groups
# (for tools such as libatsc3 that join them)
atscrx -c 32 -s atsc3 --udp-out mcast

# decode an IQ recording (cs16 at 10 MS/s is what --record writes)
atscrx -i ch27.cs16 --rate 10e6 -o ch27.ts
```

`-c` takes US RF channel numbers, not virtual channel numbers. The station's "27.1" is
not necessarily on RF 27; use a site such as RabbitEars or FCC data to find the RF
channel. You can also tune by frequency in Hz with `-f`.

Once a second, a status line on stderr shows signal quality:

* ATSC 1.0: SNR, equalizer state, carrier offset, clock offset, packet and error counts.
* ATSC 3.0: frames, SNR, carrier offset, and the FEC blocks decoded per PLP.

The transport stream goes to stdout (`-o -`); logging stays on stderr.

## Airspy Mini notes

* **Sample rate.** The ATSC signal is 6 MHz wide. The Mini's official rates are 6 and
  3 MS/s; 6 MS/s just covers the channel and the band edges are lost in the anti-alias
  filter. `atscrx` therefore asks for **10 MS/s** by default. That rate is unofficial for
  the Mini, but libairspy and most units support it; it has a couple of fixed spurs, which
  the receivers tolerate. If the device refuses, `atscrx` falls back to 6 MS/s, and
  `-r 6e6` forces it. Both standards decoded at 6 MS/s in testing.
* **Gain.**
  * The default is linearity preset 16 (`-g 16`), which suits strong urban signals.
  * Use higher values, or `--sensitivity N`, for weak, distant stations.
  * Use lower values if strong nearby transmitters overload the tuner. In ATSC 1.0 this
    shows up as a poor or unstable SNR even though the signal is strong.
  * `--lna/--mixer/--vga` set the gain stages manually.
  * In the app, the RF tab of the diagnostics window shows the input level, peak level
    and clipping while you change the gain, and inspection (D, then Inspect) tunes any
    RF channel without playing it.
* **Bias tee.** `-b` enables the 4.5 V bias tee to power a masthead amplifier.
* **CPU.** 10 MS/s of IQ is 80 MB/s of float data, so close other heavy programs.
  * ATSC 1.0 needs about one fast core.
  * ATSC 3.0 needs a few cores, depending on the modulation and how hard the LDPC decoder
    has to work. See *Performance*.

## ATSC 3.0: what you can and cannot watch

Most US ATSC 3.0 ("NextGen TV") services are delivered over ROUTE/DASH:

* video is HEVC, audio is usually AC-4;
* many services are encrypted (A3SA DRM);
* some services use MMT (MPEG Media Transport) instead of ROUTE (see
  [below](#mmt-services));
* stations sharing a channel each send their own SLT (LLS group); all are merged.

`atscrx` gets you the decoded IP packets, the ROUTE objects and the MMT assets. For each
ROUTE service in the SLT, `--route-dir DIR` writes:

```
DIR/<major.minor-name>/manifest.mpd        MPD (next to the segments)
DIR/<major.minor-name>/sls/...             other signalling: USBD, S-TSID, ...
DIR/<major.minor-name>/<segment names>     named from the S-TSID (EFDT afdt:fileTemplate)
```

An unencrypted representation can be turned into a fragmented MP4 by joining its init
segment and its media segments in order:

```sh
cat video-init.mp4 $(ls video-*.m4s | sort -V) > video.mp4
```

Encrypted segments are written too, but cannot be played. AC-4 audio needs a player that
supports it, and mainstream FFmpeg builds have no AC-4 decoder; `build/ac4dec` (built with
the AC-4 decoder) turns the AC-4 in an MP4, a DASH init + segments joined as above, or a
transport stream into a WAV file.

### MMT services

A service whose SLT entry says `slsProtocol="2"` is sent with MMT (ISO/IEC 23008-1 as
A/331 profiles it): one MMTP session (a multicast address and port) carries the
signalling on packet_id 0 and each component (*asset*: video, audio, captions) on its
own packet_id. Media come in MPUs, usually one second of an asset: the MPU metadata (the
track's `moov`, plus an MMT hint track), the movie fragment metadata (`moof`) and one
MFU per sample, split over packets. The MPT (MMT Package Table) lists the assets, where
they are sent and, in MPU_timestamp_descriptors, when each MPU is presented.

The receiver collects the MPUs of each asset and rebuilds each as a fragment of an
ordinary fragmented MP4 stream: the hint track, MMT boxes and edit list go, and decode
times are set from the MPU timestamps, on one timeline for all the assets of a service
(so audio and video stay as the encoder timed them). What the station's packaging
leaves out is handled as follows: samples that miss pieces are zero-filled, a video MPU
without its first (random-access) sample is left out, and at the start playback waits
for an MPU whose first sample is complete. Without timestamps, MPUs follow each other.
It also reads the PA message, the ATSC 3.0 signalling messages (USBD, MPD, HELD, audio,
video and caption stream properties, gzipped or not) and signed messages (the A/360
signature is not checked).

With `--route-dir DIR`, an MMT service gives:

```
DIR/<major.minor-name>/mmt/<packet_id>-video.mp4     init + every fragment: plays as it grows
DIR/<major.minor-name>/mmt/<packet_id>-audio.mp4     one file per asset (AC-4: see ac4dec)
DIR/<major.minor-name>/mmt/<packet_id>-captions.mp4  IMSC1 captions, as sent
DIR/<major.minor-name>/mmt/assets.txt                packet ids, codecs, languages, asset ids
DIR/<major.minor-name>/mmt/sls/usbd.xml, ...         ATSC 3.0 signalling contents
```

Audio and video files of one service share a timeline, so they can be joined, e.g.
`ffmpeg -i 1-video.mp4 -i 2-audio.mp4 -c copy out.mp4` (for AAC; AC-4 needs `ac4dec`
first). In the app, an MMT service plays like any other; the diagnostics window's Stream
tab shows its assets.

Other options:

* The pcap file can be opened in Wireshark, which dissects LCT/ALC.
* The pcap and the `--udp-out mcast` stream can be fed to other ATSC 3.0 tools.
* Broadcasters sometimes carry MPEG-2 TS over ALP; that comes out on `-o` just like
  ATSC 1.0.

## Command reference

```
atscrx 0.4.2 - ATSC 1.0 (8-VSB) and ATSC 3.0 (OFDM) receiver for the Airspy Mini

Tuning / source:
  -c, --channel N         US RF channel (2-69); sets the center frequency
  -f, --freq HZ           center frequency in Hz (e.g. 593e6)
  -s, --standard S        atsc1 | atsc3 | auto (default auto)
  -r, --samplerate HZ     Airspy sample rate: 10e6 (default, Mini unofficial) or 6e6
  -g, --gain N            Airspy linearity gain preset 0-21 (default 16)
      --sensitivity N     Airspy sensitivity gain preset 0-21 (instead of -g)
      --lna N --mixer N --vga N   manual gains (0-14/0-15/0-15)
      --lna-agc --mixer-agc       enable tuner AGC stages
  -b, --bias-tee          enable 4.5 V bias tee (powers a mast amplifier)
      --serial HEX        open the Airspy with this serial number
  -i, --input FILE        read IQ samples from FILE ('-' = stdin) instead of Airspy
      --format F          cf32 | cs16 | cs8 | cu8 (default cs16)
      --rate HZ           sample rate of the input file (default 10e6)
      --record FILE       also record the raw IQ (cs16) to FILE
  -t, --duration SEC      stop after SEC seconds of samples

Output:
  -o, --output DEST       transport stream output: FILE, '-' (stdout) or
                          udp://host:port (default: none)
                          ATSC 1.0: the full 19.39 Mb/s MPEG-2 TS.
                          ATSC 3.0: MPEG-2 TS carried in ALP (if any).
      --pcap FILE         ATSC 3.0: write all decoded IP packets to a pcap file
      --udp-out ADDR      ATSC 3.0: re-send each decoded UDP payload to ADDR
                          (e.g. 127.0.0.1) keeping the original port
                          ('mcast' = to the original multicast group)
      --plp LIST          ATSC 3.0: decode only these PLP ids (e.g. 0,1)
      --route-dir DIR     ATSC 3.0: write the services into DIR: ROUTE objects
                          (SLS fragments, MPD, DASH init/media segments) and
                          MMT assets (one fragmented MP4 file per asset)
      --ip-input FILE     ATSC 3.0: read the IP stream from a pcap file (as
                          written by --pcap, or captured on a network) instead
                          of RF; use with --route-dir and/or --udp-out

ATSC 3.0 receiver:
      --threads N         LDPC worker threads (default: cores - 1)
      --ldpc-iter N       maximum LDPC iterations (default 30)
      --ce-alpha X        channel estimate time smoothing, 0.05-1 (default 0.3;
                          use 1 for fast-moving/mobile reception)
      --ce-linear         linear instead of Wiener frequency interpolation

ATSC 1.0 equalizer:
      --ffe N --ffe-pre N --dfe N   tap counts (default 64 / 20 / 128)
      --eq-every N        adapt every Nth data symbol (saves CPU)
      --mu-train X --mu-dd X      normalized LMS steps (default 0.1 / 0.06)
      --pll-bw HZ         pilot PLL bandwidth (default 400)

Misc:
  -v, --verbose           more logging (repeat for debug)
  -q, --quiet             only errors and the channel list
      --status SEC        status interval (default 1, 0 = off)
```

## How it works

**ATSC 1.0** (`src/atsc1.cpp`), from IQ to transport stream:

1. **Pilot and carrier.** The pilot is found with an FFT and tracked by a PLL.
2. **Matched filter.** An RRC matched filter is evaluated at the symbol instants by a
   polyphase interpolator.
3. **Timing.** Data-aided timing recovery locks on the segment sync.
4. **Field sync.** PN511 detection gives field sync; the AGC also runs here.
5. **Equalizer.** An LMS FFE + DFE is trained on the field sync, then runs decision-directed.
6. **Trellis.** 12 interleaved 8-state Viterbi decoders.
7. **Deinterleave.** A 52-segment convolutional deinterleaver.
8. **Reed-Solomon and derandomizer.** RS(207,187), then derandomizing.
9. **Output.** The resulting TS is written out and fed to the PSIP/PSI analyzer.

The DSP runs as a three-thread pipeline.

**ATSC 3.0** (`src/atsc3*.cpp`):

1. **Resample.** IQ is resampled to 6.912 MS/s.
2. **Bootstrap.** Detection and decoding, with a carrier offset search up to ±9 kHz.
3. **OFDM demodulation.** Symbols are demodulated with a phase-continuous NCO.
4. **Channel estimation:**
   * least-squares estimates at the pilots;
   * common phase and timing drift tracked from the continual pilots;
   * time smoothing;
   * Wiener interpolation across frequency.
5. **Deinterleave.** Frequency deinterleaving.
6. **L1 signalling.** L1-Basic and L1-Detail are decoded.
7. **PLP cells.** Cells are extracted per PLP, then time-deinterleaved (CTI/HTI). For
   LDM, the core layer is decoded with the enhanced layer counted as interference; its
   decided codewords are mapped back onto the constellation, subtracted from the
   deinterleaved cells, and what remains is decoded as the enhanced layer.
8. **Worker pool:**
   * max-log demapping (an exact fast path for the symmetric 2-D NUCs);
   * bit deinterleaving;
   * layered normalised min-sum LDPC, SIMD across 8 codewords;
   * BCH/CRC.
9. **IP layer.** Baseband packets → ALP (each packet boundary checked against the
   baseband packet pointer) → IPv4 (fragments reassembled) / UDP → pcap, UDP, LLS
   (plain and signed tables), ROUTE, MMT (`src/atsc3_mmt.cpp`: MMTP packets → MPUs →
   fragmented MP4, timed from the MPT).

The sample clock is tracked from frame to frame through the resampler.

## Performance

Measured on a 2-core 2.1 GHz Xeon VM. A recent Mac should be faster, especially for the
FFTs, which use vDSP there.

| Standard | Signal | Decode time |
|---|---|---|
| ATSC 1.0 | 4 s at 10 MS/s | 3.6 s (real time on two cores) |
| ATSC 3.0 | 1.87 s of a 23.8 Mb/s 256-QAM 9/15 PLP at 10 MS/s | 2.4 s with one LDPC thread |

The ATSC 3.0 run used the radix-2 FFT fallback. On a Mac the LDPC work spreads over
`cores − 1` threads. Weak signals need more LDPC iterations, so they cost more CPU.

## Test tools

| Tool | What it does |
|---|---|
| `build/a3test` | ATSC 3.0 unit tests: layouts, interleavers, BCH, LDPC, L1 FEC, demapper, PLP FEC, bootstrap. |
| `build/a3linktest` | Link layer and signalling tests: ALP kinds and resynchronisation, LMT, TS null packets, signed and grouped LLS, IPv4 fragments, signed SLS envelopes, `afdt:fileTemplate`, entity mode, and random input (run it under ASan). |
| `build/a3mmttest` | MMT receiver tests: MPUs with and without hint samples, fragmented, aggregated, shuffled and repeated MFUs, metadata before or after the samples, several movie fragments per MPU, losses, PA/MPT/ATSC 3.0/signed signalling, a second MMTP session, timestamp jumps; then mutated packets (run it under ASan). `a3mmttest [--fuzz N] file.pcap ...` also rebuilds and fuzzes the MMT services of pcaps. |
| `tests/run_mmt_e2e.sh` | MMT end to end: `make_atsc3_pcap.py --mmt` → `atscrx --ip-input` → every rebuilt sample and timestamp compared with the DASH segments it was packaged from; then the same with 0.5 % of the MMT packets dropped. Run it from `build/`; needs python3 and ffmpeg with libx265. |
| `tests/run_atsc3_e2e.sh` | End-to-end ATSC 3.0 tests: generator → channel simulator → receiver → bit-exact comparison. Run it from `build/`; needs python3 + numpy. |
| `build/atsc3gen` | ATSC 3.0 test transmitter: one or two subframes (`--sf1`), one or two PLPs, LDM (`--ldm`), TS or IP (LLS, UDP, ROUTE) input, cf32 output at 6.912 MS/s. IP signalling as stations send it: `--lls 1` (SLT only in a SignedMultiTable), `--alp-concat`, `--ip-frag`, `--bbp-pad`, `--sls-signed`. |
| `tools/chansim.py` | Channel simulator: resampling with an Airspy-like filter, carrier offset, clock error (ppm), multipath (`--echo=us:dB:deg`), AWGN. Writes cs16. |
| `tools/gen_atsc1_gr.py` | ATSC 1.0 transmitter built on GNU Radio's gr-dtv (needs GNU Radio). |
| `tools/make_test_ts.py` | MPEG-2/AC-3 test transport stream with a TVCT (needs ffmpeg). |
| `tools/make_random_ts.py` | Random test transport stream. |
| `tools/tscompare.py` | Compares a received TS with the transmitted one. |
| `tools/check_route.py` | Checks the ROUTE output of an `atsc3gen --ip` signal. |
| `tools/gen_atsc3_tables.py` | Regenerates `src/atsc3_*tables_gen.*` from gr-atsc3 sources. |
| `tools/make_psip_ts.py` | ATSC 1.0 multiplex for the app's virtual tuner: two programs, PSIP channels and guide, two audio languages (needs ffmpeg). |
| `tools/make_atsc3_pcap.py` | ATSC 3.0 broadcast as a pcap for the virtual tuner: SLT, ROUTE/DASH with HEVC + AAC, a DRM and an AC-4 service (needs ffmpeg with libx265; `--ac4-from` for real AC-4; `--signed` for signed signalling; `--mmt` for two MMT services packaged in two styles). |
| `tools/make_icon.py` | Draws the app icon (`app/AppIcon.icns`; needs Pillow). |
| `tools/macos/build_app.sh` | Builds the standalone Mac app (see [above](#the-standalone-app-apple-silicon)). |
| `tools/macos/bundle_dylibs.py` | Copies an app's non-system libraries into it, rewrites the references, signs it, and checks the result the way dyld resolves paths. `--check-only` just checks. |
| `build/ac4dec` | AC-4 to WAV (float) from a TS, MP4/fMP4 or raw AC-4 sync frames, with frame and channel statistics. Built with the AC-4 decoder. |
| `tests/fuzz_ac4.c` | libFuzzer harness for the AC-4 decoder (build command inside). |
| `tests/check_mkv_flac.sh` | Checks the Matroska and FLAC writers (used for decoded AC-4): FFmpeg must decode their output bit-exact. Needs ffmpeg. |
| `atsctv --autotest FILE` | Drives the viewer from a script (keys, waits, screenshots, mpv properties); how the screenshots in development were taken. With `ATSCTV_TEST_HIDPI=2` the window has two pixels per point, as on a Retina Mac, so layouts can be checked at a MacBook's sizes on any machine. |
| `atsctv --check` | Starts SDL and libmpv without a window, lists versions and the ATSC decoders, and the Airspy. |

Example ATSC 1.0 loop test:

```sh
python3 tools/make_test_ts.py test.ts 8
python3 tools/gen_atsc1_gr.py test.ts tx.cf32
python3 tools/chansim.py tx.cf32 rx.cs16 --in-rate 10762237.762 --out-rate 10e6 --snr 25 --cfo 1500 --ppm 8
./build/atscrx -i rx.cs16 -s atsc1 -o out.ts && python3 tools/tscompare.py test.ts out.ts
```

## Source layout

| Path | Contents |
|---|---|
| `src/main.cpp` | Command line, Airspy/file sources, output sinks |
| `src/io.*` | Airspy Mini source (libairspy, float IQ), IQ file I/O, TS sinks |
| `src/dsp.*`, `src/simd8.h` | FFT, filter design, polyphase resampler, 8-lane SIMD helpers |
| `src/atsc1.*`, `src/rs.*`, `src/ts.*` | ATSC 1.0 receiver, Reed-Solomon, PSI/PSIP analyzer |
| `src/atsc3.*` | ATSC 3.0 receiver (synchronisation, OFDM, channel estimation, framing) |
| `src/atsc3_bootstrap.*`, `atsc3_l1.*`, `atsc3_frame.*` | Bootstrap; L1 signalling; frame layout and time interleavers |
| `src/atsc3_phy.*`, `atsc3_fec.*`, `atsc3_ldpc.*` | Pilots, frequency interleaver, constellations, BCH; demapper, bit interleaver; LDPC |
| `src/atsc3_alp.*`, `atsc3_route.*`, `atsc3_mmt.*` | ALP, IP/UDP, LLS/SLT, pcap; ROUTE object extraction; MMT reception (MMTP, signalling, MPU → fragmented MP4) |
| `src/atsc3_*tables_gen.*` | Generated tables (from gr-atsc3) |
| `app/main.cpp` | ATSC TV: window, OpenGL, event loop, test scripting |
| `app/tuner.*` | One tuner: Airspy or virtual files, ATSC 1.0 / 3.0 detection and demodulation |
| `app/engine.*` | Channel scan, live program feed, recording, schedule |
| `app/psip.*` | PSIP tables (MGT, VCT, EIT, ETT, STT) and the single-program filter |
| `app/a3feed.*` | ATSC 3.0 service playback: ROUTE objects → DASH init/media, or MMT assets → rebuilt fragments → player streams |
| `app/ac4audio.*` | AC-4 DASH audio → decoder → PCM Matroska for the player, FLAC Matroska for recordings |
| `src/isobmff.*`, `src/mkvwriter.*`, `src/flacenc.*` | MP4/fragmented MP4 reader; Matroska audio writer; FLAC encoder |
| `app/player.*` | libmpv: OpenGL rendering, in-memory live streams, tracks, pause buffer |
| `app/ui.*` | The interface (Dear ImGui): banner, guide, lists, settings, scan, recordings |
| `app/ui_diag.cpp`, `app/ui_common.h` | The diagnostics window, RF inspection and reports; shared drawing helpers |
| `app/applog.*` | The in-app log (receiver, mpv and app messages) |
| `app/model.*`, `app/json.*` | Settings, channel list, guide, schedule (JSON files) |
| `third_party/ac4/` | Librempeg's AC-4 decoder and the FFmpeg-compatibility layer it is built with |
| `third_party/` | Dear ImGui (MIT), Roboto font (Apache 2.0) |
| `tools/macos/` | Standalone app build script and library bundler |

## License

GPL-3.0-or-later; see `LICENSE`.

* The ATSC 3.0 tables are generated from **gr-atsc3** by Ron Economos (GPLv3), and the
  test transmitter follows its structure.
* The ATSC 1.0 implementation follows A/53 and was checked against GNU Radio's **gr-dtv**
  (GPLv3).
* libairspy is BSD-licensed.
* The viewer uses libmpv (GPL/LGPL) and SDL2 (zlib), linked from the system; it includes
  Dear ImGui (MIT, `third_party/imgui/LICENSE.txt`) and the Roboto font (Apache 2.0,
  `third_party/fonts/LICENSE-Roboto.txt`).
* The AC-4 decoder (`third_party/ac4/ac4dec.c`, `ac4dec_data.h`) is from **Librempeg**
  by Paul B Mahol (GPL-3.0-or-later), commit d801120 (2026-11-28). Changes, each marked
  `atscrx:`: its libavcodec registration is left out, and four checks reject damaged
  frames that fuzzing showed could overflow a shift or index past the A-SPX arrays.
  `ac4_compat.*`, `ac4_api.c` and `compat/` supply the parts of FFmpeg's API it uses
  (renamed for the linker, so they never replace the real FFmpeg's functions in the
  app).
* The standalone app built by `tools/macos/build_app.sh` contains Homebrew's builds of
  mpv, FFmpeg (GPL build, with x264/x265), SDL, libairspy, libusb and their dependencies,
  each under its own license.
