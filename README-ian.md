# Ian's Muse Gadget build

Waveshare ESP32-S3-Touch-AMOLED-2.16 running Muse Gadget firmware with:

- **TTS**: replies spoken by Ian's backend (`lab.ianonai.work/tts`, MiMo
  preset voice **Dean**), streamed PCM16/24 kHz, resampled on-device.
  Direct connection — it does not go through the board's proxy.
  Speaker off (Settings) or any fetch failure falls back to the stock
  silent caption pacing.
- **Avatar**: R.Daneel, Q-style robot detective
  (`esp32/components/muse/avatar/muse_pixel.c`, gitignored upstream;
  force-add it if it should live on the fork). The character is one
  self-contained file implementing `muse_pixel.h` — swap the file to
  swap the face.
- **Proxy**: the board's cloud traffic goes through the Mac's
  Shadowrocket proxy sharing (SOCKS5 192.168.10.226:7890), configured
  on the board per Wi-Fi network. TTS bypasses it (domestic endpoint).
- **Dual persona**: R.Daneel <-> Danbai (蛋白, the cat), one switch for
  face + voice + character. See "Persona" below.

## Persona: R.Daneel / Danbai (蛋白)

Switch in **Settings > Avatar > Persona** (tap to toggle), or from the
serial console (`make monitor`): `persona` reports the current one,
`persona=danbai` / `persona=daneel` switch; replies look like
`@persona {"persona":"danbai"}`. The choice persists in NVS across
reboots. Switching also flips the avatar Source for you (Danbai =
Built-in pixel face, Daneel = My Muse HD image); if you toggle Source by
hand afterwards, face and persona can disagree until you switch persona
again.

- **R.Daneel** (default): HD personal avatar when synced (pixel Daneel
  otherwise), Dean voice, voice notes carry a
  `[persona:daneel] reply as R.Daneel, not Danbai. ` marker.
- **Danbai**: 64x64 pixel cat head on black (neutral / surprised /
  speaking / happy / angry / sleepy by state, blink at idle), female
  preset voice **冰糖**, a meow appended to the last sentence of each
  reply (backend `meow:true`), and voice notes carry a
  `[persona:danbai] reply as Danbai, not R.Daneel. ` marker.

The persona is snapshotted when a reply starts speaking, so switching
mid-sentence never changes the voice halfway; the next reply uses the
new persona.

### Each persona has its own chat

Board conversations no longer land in the main chat: R.Daneel talks in
the **R.Daneel · 小方盒** side chat and Danbai in **蛋白 · 小方盒**, so
the two characters keep separate contexts (the marker above stays as a
belt-and-braces identity hint). Switching persona moves the board's
reply subscription to the other chat; a reply still in flight from the
old chat is dropped rather than played under the new face, and it stays
readable in that chat in the app.

The chat IDs are local config, never committed. `make build` /
`make flash` read them from:

```sh
~/.config/muse-gadget/daneel-chat-id   # R.Daneel · 小方盒 chat UUID
~/.config/muse-gadget/danbai-chat-id   # 蛋白 · 小方盒 chat UUID
```

and inject them into the gitignored `esp32/devices/sdkconfig.ian.local`
alongside the TTS token. A missing or malformed ID file means that
persona falls back to the main chat (the old behavior); the build log
says which chat each persona will use, without printing the IDs. To
point a persona at a different chat, replace the UUID in its file and
reflash.

## One-time setup

1. ESP-IDF **v6.0.3** side by side with the 5.5.5 used for wuerfel
   (the Makefile always activates 6.0.3 explicitly):

   ```sh
   make idf        # installs to ~/esp/esp-idf-v6 if missing
   ```

2. TTS token file (value from the server's `WUERFEL_TTS_TOKEN`):

   ```sh
   mkdir -p ~/.config/muse-gadget
   printf %s '<token>' > ~/.config/muse-gadget/tts-token
   chmod 600 ~/.config/muse-gadget/tts-token
   make tts-check  # expect HTTP 200 and a few seconds of PCM
   ```

   The Makefile injects it into the gitignored
   `esp32/devices/sdkconfig.ian.local` at build time. It never enters
   git and is never printed. Without the file the build still works;
   replies are silent captions.

3. Shadowrocket on the Mac: proxy sharing **on**, **HTTPS decryption
   off** (the board cannot trust the MITM root CA), and a DHCP
   reservation so 192.168.10.226 stays this Mac's address.

   ```sh
   make proxy-check
   ```

## Flash workflow (in this order)

```sh
make backup    # full 16 MB flash -> backups/ with sha256. FIRST, always.
make build     # s3-216 firmware with TTS + Daneel
make flash     # build + flash via tools/muse/board.sh (hash-verified)
make token     # prints SDK token + pairing + board proxy steps
make monitor   # serial log; type >sdk_token=<token> here
```

Then pair in the Muse app (Settings > Devices > Developer mode >
Allow community devices, Add Device, confirm with KEY3) and set the
board proxy (Settings > Wi-Fi > home network > Configure Proxy >
Manual: SOCKS5, 192.168.10.226, 7890, no auth).

Hold KEY3 (right top button) to talk. Replies speak in Dean's voice;
captions follow the audio. PWR also talks; BOOT is the aux button;
息屏时用 KEY3 唤醒（PWR 唤不醒，硬件限制）。

## Rollback

```sh
make restore                    # newest backup, asks for confirmation
make restore BACKUP=backups/waveshare-s3-216-YYYYMMDD-HHMMSS.bin
```

Restores the whole 16 MB image (wuerfel firmware and its settings).
The gadget firmware and wuerfel cannot coexist; switching is a
full-flash restore each way.

## Known limits / untested

- Nothing here has run on hardware yet. First flash is the test:
  watch `make monitor` for `ian_tts` logs and internal-RAM warnings.
- A second TLS session (TTS) runs beside the Muse session on a board
  with ~14-35 KB internal RAM free when settled. Buffers/stacks are in
  PSRAM and mbedTLS allocations already go to PSRAM
  (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`), but if TTS fetches fail under
  load, this is the first suspect. Failure mode is graceful: silent
  captions.
- Reply text kept on this board is 1 KB (`TEXT_MAX`), so very long
  replies are spoken truncated to what the caption path kept. Chunking
  is ≤500 code points per backend request (backend truncates at 600).
- Each sentence chunk is its own HTTPS request (TLS handshake each).
  Long replies may pause briefly between chunks; the 6 s ring buffer
  usually hides it.
- Cancelling mid-fetch can wait for the current HTTP read to time out
  (12 s worst case) before the TTS task settles; audio stops at once
  because the ring is dropped and the session drains the reply buffer.
- Battery behaviour of the gadget firmware on this board was verified
  upstream on USB power only; TTS adds Wi-Fi + speaker load.
- IMU, RTC and TF card are not integrated by the upstream profile.
- The avatar preview (`preview/daneel-states.png` in the staging
  bundle, not copied to the repo) is the exact renderer output at
  64x64, scaled 4x: boot / idle / listening / thinking(working) /
  speaking / happy / error / off.
