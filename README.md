# ka9q-freedv

A Linux receiver for the RADE V2 waveform in FreeDV 3. The C service joins existing
ka9q-radio IPv4 multicast streams, decodes up to eight configured channels, and
serves receiver telemetry and 16 kHz mono PCM through HTTP. The test dashboard
shows each receiver's lock, SNR, offsets, signal level, and RTP counters.

## Install for ka9q-web

On a Debian or Ubuntu ka9q-web 2.97.1 host, run:

```sh
git clone https://github.com/wa2zkd/ka9q-freedv.git && cd ka9q-freedv && ./install.sh
```

The installer handles build dependencies, installs and starts the service, and
configures the standard enabled ka9q-web nginx site. It uses ka9q-web's radiod
status name and the loopback interface by default. Specify `--radio hf.local
--interface lo` to override those values on a fresh install. The installer
tries ports 8098–8110 in order, or you can choose one with `--port 8099`.
Use `--nginx-site /path/to/site.conf` for a different site with a `/freedv/`
route, or `--no-nginx` to run the service on its own. Existing systemd settings
in `/etc/ka9q-freedv.env` are preserved when you rerun the installer.

Refresh ka9q-web and select **FreeDV**, then **Listen**. The decoder follows Main
Tuning.

## Build

On Debian or Ubuntu, use `build-essential cmake pkg-config git libevent-dev
libsamplerate0-dev libsndfile1-dev`. CMake also needs a standard shell and tar for
the Opus build. The service needs librade, libevent, libsamplerate, and libsndfile
at runtime. The RADE weights and the Opus/FARGAN implementation are part of
librade.

```sh
git clone --branch v2.0.0 --depth 1 https://github.com/freedv/rade_c.git deps/rade_c
git -C deps/rade_c rev-parse HEAD
cmake -S deps/rade_c -B deps/rade-build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PWD/deps/install"
cmake --build deps/rade-build --parallel
ctest --test-dir deps/rade-build --output-on-failure
cmake --install deps/rade-build

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$PWD/deps/install" \
  -DCMAKE_INSTALL_PREFIX="$PWD/deps/install" \
  -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib'
cmake --build build --parallel
cmake --install build
```

The tested release commit is `9d7a950dd6139d3a054a57a98aa19fae52471f6c`.
It exports API 2.5 and builds Opus 1.6.1 with RADE's patches and FARGAN enabled.
For offline builds, use `-DOPUS_URL=/path/to/opus-1.6.1.tar.gz` and
`-DOPUS_URL_HASH=SHA256=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1`.

The modem consumes 8 kHz float32 complex samples. The service feeds real USB
audio with Q set to zero and applies RADE's real-input scale. It uses
`rade_nin()` before every demodulation call and sends the resulting features
to the public speech synthesis API. It reports SNR in dB referenced to 3 kHz,
frequency offset in Hz, and sample clock offset in ppm while locked.
[FreeDV 3 release](https://freedv.org/freedv-3-0-0-released/) · [RADE C API](https://github.com/freedv/rade_c/tree/v2.0.0/src)

RADE C uses BSD-2-Clause. Its source has additional per-file notices, and the
bundled Opus has separate BSD-style terms. Keep the installed
`share/doc/rade_c/LICENSE` and `share/doc/rade_c/COPYING.opus` with redistributed
RADE binaries and consult the upstream license inventory.
[RADE C license inventory](https://github.com/freedv/rade_c/tree/v2.0.0#licence)

## Run

```sh
deps/install/bin/ka9q-freedv serve --interface eth0 \
  --channel 20m,239.255.53.17,101,14236000
```

Replace the interface, group, SSRC, and optional display frequency with the
values from your existing radiod stream. Repeat `--channel` for additional
channels. All configured groups use `--rtp-port` (default 5004). An omitted
interface uses the Linux routing default for the group. With a local radiod
output using TTL 0, join the interface on which radiod sends that output.

Use clean USB mono signed 16-bit big-endian PCM. Supported RTP payload types
are 125 (8 kHz), 122 (12 kHz), 119 (16 kHz), 116 (24 kHz), 11 (44.1 kHz), and
112 (48 kHz). The receiver resamples to 8 kHz as needed. Configure the required
SSRC explicitly, even if only one stream currently uses that group. Keep
squelch off on the modem stream. Packet gaps up to 100 ms are filled with zeros.
Larger gaps, rate changes, and reconnects after two seconds reset acquisition.
Late packets are dropped.
[ka9q-radio payload table](https://github.com/ka9q/ka9q-radio/blob/5089c75da7a537d20613c01da26a5afc38adf810/src/rtp.c)

Open `http://127.0.0.1:8088/` and select **Listen** on a channel. For remote
access, use an SSH tunnel or a reverse proxy. The service defaults to loopback
and has no authentication.

For systemd, configure both CMake builds with an install prefix of
`/opt/ka9q-freedv` and `-DCMAKE_INSTALL_LIBDIR=lib`. Install those builds, then
install the example settings and the systemd unit:

```sh
sudo install -m 644 systemd/ka9q-freedv.env.example /etc/ka9q-freedv.env
sudo install -m 644 systemd/ka9q-freedv.service /etc/systemd/system/ka9q-freedv.service
sudoedit /etc/ka9q-freedv.env
sudo systemctl daemon-reload
sudo systemctl enable --now ka9q-freedv.service
```

Use your existing settings if `/etc/ka9q-freedv.env` is already present.

## ka9q-web

With [ka9q-web 2.97.1](https://github.com/wa2n-code/ka9q-web/tree/development),
select **FreeDV** under **Decoders** to open the receiver over the S-meter.
The nginx template proxies `/freedv/` to the service on `127.0.0.1:8098`.
On the ka9q-web host, set `/etc/ka9q-freedv.env` to match your radio, for example:

```sh
KA9Q_FREEDV_ARGS='--bind 127.0.0.1 --http-port 8098 --dial-radio hf.local --interface lo'
```

Restart `ka9q-freedv` after editing the configuration. If you use a custom nginx
site, add the matching `/freedv/` proxy route to the active configuration.

With `--dial-radio hf.local --interface lo`, the FreeDV panel follows the
frequency confirmed by Main Tuning. Replace `hf.local` with the radiod status
name and `lo` with its multicast interface. Dial following uses the installed
`tune` program and a dedicated PCM multicast group. The service shares a
decoder between browsers on the same frequency and lets unused channels expire.
The standalone dashboard remains available for explicitly configured fixed channels.

## Test

```sh
curl -fL https://raw.githubusercontent.com/freedv/freedv-gui/v3.0.0/wav/all_radev2.wav -o all_radev2.wav
build/ka9q-freedv decode all_radev2.wav decoded.wav
deps/rade-build/src/rade_tx_wav --v2 deps/rade_c/input_sample.wav modem.wav
sox modem.wav modem-48k.wav rate 48000
python3 tests/smoke.py build/ka9q-freedv modem.wav modem-48k.wav
```

The official test recording is 8 kHz mono PCM with SHA-256
`4fadf4988e63f262ad42e5b30c3800f12fb7014a5753dfcecdd82a7d6073dc21`.
The reference WAV decoder and this project both produced 792,960 speech samples
(49.56 seconds at 16 kHz) and detected an end of over. The locally transmitted
sample produced 154,240 samples in both the 8 kHz and 48 kHz offline paths.
The smoke test uses loopback multicast with TTL 0. Python and SoX are test-only.

## HTTP

- `GET /api/channels` returns the configured channels and current telemetry.
- `POST /api/dial` accepts a JSON integer frequency in Hz when `--dial-radio`
  is configured. Poll while tuned to keep the receiver active. Decoded speech
  uses `GET /api/dial/audio/{frequency}` with the same cursor format as below.
- `GET /api/audio/{id}` returns an empty body with the current sample cursor in
  `X-PCM-Next`. Poll with `?since={cursor}` for 16 kHz mono signed PCM16LE.
  `X-PCM-Start` identifies the first sample in the response. A cursor jump
  denotes an expired or reset buffer. The service retains up to 500 ms.
