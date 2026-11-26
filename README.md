# Audiobooks for RG35XX Plus

## ⬇️ Download

**[Click here for the latest version](https://github.com/DevPaulTan/AudioBook/releases/latest)**, then under **Assets** click `Audiobooks-vX.X.X.zip` to download it.

1. Unzip it. Inside is an `APPS` folder.
2. Copy everything inside `APPS` into `Roms/APPS` on your SD card.
3. Start the app from **App Center** on your device.

An [Audiobookshelf](https://www.audiobookshelf.org/) client and local audiobook player for Anbernic RG35XX handhelds (stock firmware).

- Browse your Audiobookshelf server: Home shelves, Books, Series, Authors, Collections
- Progress syncs both ways with the server (and so with the phone apps)
- Download books to the SD card for offline listening; offline progress syncs later
- Plays your own files too: m4b, m4a, mp3, ogg, opus, flac, wav, wma (with chapters)
- Captions from .srt / .vtt / .lrc files
- Speed control, sleep timer, remappable buttons, 8-bit theme

| Library | Player |
|---|---|
| ![Library of books on the SD card](screenshots/library.png) | ![Now playing screen](screenshots/player.png) |

<sub>Screenshots use public-domain classics with demo covers.</sub>

## Install

1. Download the latest zip from [Releases](../../releases).
2. Copy `Audiobooks.sh` and the `Audiobooks` folder into `Roms/APPS` on the SD card.
3. Start **Audiobooks** from the App Center.

Full usage and button list: [package/README.txt](package/README.txt).

## Build

Built inside WSL Ubuntu 22.04 (glibc matches the device) with an aarch64 cross compiler:

```
make pc rg dist
```

`pc` is an x86_64 build for testing, `rg` is the device build, and `dist` produces `dist/APPS` ready to copy to the card.

## Licenses

App code: MIT (see [LICENSE](LICENSE)). Uses FFmpeg (LGPL 2.1, audio-only build without GPL parts), Sonic (Apache 2.0) and stb (public domain / MIT); see `package/licenses/`.

## Support

If you find this useful, you can support development via the **Sponsor** button on this repo.
