Audiobooks for Anbernic handhelds (RG35XX family, stock firmware)
=================================================================

An Audiobookshelf client + audiobook player.

INSTALL
  Copy Audiobooks.sh and the Audiobooks folder into Roms/APPS on the SD card.
  Start "Audiobooks" from the App Center.

AUDIOBOOKSHELF
  Home > Connect to Audiobookshelf. Server address as you open it in a
  browser, e.g. 192.168.1.20:13378 or https://abs.example.com.
  Log in with username + password, or with an API key (ABS 2.26+:
  Settings > API Keys). You can also create abs.cfg in the Audiobooks
  folder by hand:
      server=http://192.168.1.20:13378
      apikey=PASTE_KEY_HERE
  A library opens with tabs (L1/R1): Home (the server's shelves: continue
  listening, continue series, recently added...), Books, Series, Authors,
  Collections. Series list their books in reading order. START sorts,
  L2/R2 jumps to the next/previous letter. The app remembers the last tab.
  Progress syncs both ways with the server (and so with the phone apps).
  Books can be downloaded to the SD card for offline listening; progress
  made offline is sent the next time the server is reachable.

YOUR OWN FILES
  Put books into an "Audiobooks" folder on the SD card (one folder per
  book, or Author/Title folders, or single .m4b files). Formats: m4b, m4a,
  mp3, ogg, opus, flac, wav, wma. Chapters from m4b files are used;
  multi-file books get one chapter per file. cover.jpg/folder.jpg is used
  as cover, else the embedded cover.

SUBTITLES / CAPTIONS
  .srt, .vtt or .lrc files next to the audio files are shown as captions
  (named like the audio file, or one file for a single-file book). Works
  for SD card books and on the server; downloads include them. Books with
  captions show "CC". SELECT+X: captions beside the cover -> full screen -> off.

BUTTONS (player)
  A play/pause   L1/R1 skip back/forward   L2/R2 -/+ 1 minute
  LEFT/RIGHT previous/next chapter   UP/DOWN volume   X speed
  Y sleep timer   START chapters   B back   SELECT home <-> player
  MENU menu   SELECT+B screen off   SELECT+MENU lock   SELECT+START exit
  SELECT+X captions

CONTROLS, HELP, THEME
  Settings > Controls: put any player function or global action on another
  button or a combo of up to 3 buttons (pick it, press A, hold the buttons,
  let go). Saved in controls.cfg. Hold RIGHT + B + A together anywhere to
  put every button back to default (works even when locked).
  Settings > Help (also in the MENU) lists all buttons as currently set.
  Settings > Theme: Default or 8-bit look.

OTHER HANDHELDS / FIRMWARES
  If buttons are wrong, create buttons.cfg with joystick button numbers:
      a=0
      b=1
      x=3
      y=2
      l1=4
      r1=5
      l2=9
      r2=10
      select=6
      start=7
      menu=8
  log.txt in the Audiobooks folder shows what happened.

Uses FFmpeg (LGPL 2.1, built audio-only without GPL parts) and
Sonic (Apache 2.0) - see licenses/.
