# Subtitles

The runtime draws the game's dialogue as subtitles, placed where each line comes from. It can also draw closed captions for other sounds.

## The lines

The text comes from the subtitle pipeline in `I:\whisper-20250625\crimsonskies`:

1. `cs_extract.py` unpacks the game's sound archives.
2. `cs_pipeline.py` transcribes them (Whisper, cross-checked).
3. `cs_export.py` writes the data.

Copy the output `output\game\subtitles_<lang>.txt` into a `subtitles\` folder beside the exe. Each line of the file is one cue:

```
key<TAB>start_ms<TAB>end_ms<TAB>speaker<TAB>text
```

A speaker of `*` marks a sound effect caption, `*music` a music caption, `*ambience` a place's sound that goes on (a storm, a sandstorm, a fire) and `*ui` a menu, pickup or scoring sound.

## Sound captions

`cs_export.py` takes the caption text from `cs_captions.py`, a table written from the sounds' own names and where the game plays them, in English, German and French: "[plane explodes]", "[heavy door slams shut]", "[token collected]", "[menu selection]". The pipeline's sound classifier guessed from the audio alone and was often wrong for game effects, so its tags are used only for a sound the table does not cover (none at present). The table matches a key exactly, then by its family (`planeexplode_!03` is `planeexplode`, `gun_2d` is `gun`), then by patterns (`landingstrip-*takeoff` is "[plane takes off]").

Besides the archives' sounds, every level bundle (`*.bin`) carries about 65 effects of its own (guns, cannons, rockets, flak, lightning, trains, chickens…) and the menu bundles carry the menu clicks. The table names these too (`BUNDLE_KEYS`).

The runtime shows a looping sound's caption once, and again only after 90 seconds without it; a one-off effect's caption stays up at least 3 seconds. The same words from two sounds at once (every engine on screen is "[engines drone]") are shown once. Captions draw in the menus, loading screens, cutscenes and play alike.

## Music

Music captions come from the track names: `Battle`, `PreBattle`, `Boss`, `Win`, `Defeat`, `Flyaround`… become "[Intense battle music]", "[Tense music builds]", "[Dramatic music]" and so on, in English, German and French. When the pipeline's CLAP labels find a style (swing, jazz, orchestral), it is added to the caption. The captions need no transcription, so `cs_export.py` writes them even before the pipeline has run.

The runtime shows a music caption for its first 5 seconds, when the track starts, with a music note drawn either side. It is not repeated while the track loops; a track quiet for 90 seconds is captioned again when it returns. Music captions always sit at the bottom.

## Which sound is playing

The game keeps its sounds as stored members of zip archives (`SH_dialog_sound.zip`…). Three steps tie a voice to its line:

1. **Reading:** each guest read of a sound zip (`kernel/files.cpp`) is matched to its member through the archive's central directory (`audio/sound_names.cpp`). The memory it filled is remembered with the member's key: its file name in lower case, without `.wav` and `_DE`/`_FR`.
2. **Handing to DirectSound** (`xdk/dsound.cpp`): a stream packet is matched to its key when it is queued; a buffer when it is played.
   Sounds not read that way are found by their bytes: every sound zip and bundle the game opens is indexed once (32-byte block hashes every 512 bytes) on a background thread, and the index is cached in `cache\sound-index\`, so later levels load it at once. A buffer handed to DirectSound in any format (PCM or Xbox ADPCM) is looked up in it, with a bit filter and a small answer cache keeping lookups cheap.
3. **Timing:** the front packet's offset (or the buffer's), plus the play cursor, gives the exact time into the line.

The voice language comes from the dialogue archive the game reads, and `subtitles_language = "auto"` follows it.

## Movies

The cutscene movies (`bink1\*.bik`) carry their dialogue inside the movie, not in a sound archive. Each story
movie has four stereo audio tracks: 0 is the music and effects, and 1, 2 and 3 are the voices alone in English,
German and French (mono, the same on both sides; checked with Whisper's language detection). Logos and the credits
have one track and no dialogue.

- **Pipeline:** `cs_extract.py` writes each voice track with FFmpeg (the game's `tools\ffmpeg`, or `--ffmpeg`) as
  `audio/dialog_Movies[_DE|_FR]/Movie_<name>[_DE|_FR].wav`, `kind` `cinematic_dialogue`. Its key is
  `movie_<name>` (lower case), and it goes through the speech profile like other dialogue.
  `cs_pipeline.py --only dialog_Movies` transcribes just these.
- **Runtime:** while a movie plays (`gpu::movies::Now`, from the Bink hooks), the subtitles add a voice for
  `movie_<name>`, timed by the frame shown over the movie's frame rate (the Bink struct's `+0x14` / `+0x18`). A
  sound of the same name played on its own (the opening's `sh_opening`) is left out, so a line shows once.
  Movie lines are drawn at the bottom.

## Where a line goes

This is `gpu/subtitles.cpp`, drawn through ImGui's background draw list after the game's frame.

- **3D voices:** the line is drawn at the source.
  - If DirectSound's listener is within 150 units of the camera, the sound's space is taken as the world's. The source position is then projected with the frame's View × Projection, so the line sits under the plane.
  - Otherwise the voice's azimuth and elevation from the listener are taken as the camera's.
  - On screen: the speaker's name (Impact, in the speaker's colour), the text below it, and a ring and tick at the source.
  - Off screen: the line is placed on the edge toward the source (left, right, top or bottom), with an arrow pointing at it. Sources behind use their direction in camera space (left, right or top by their side or height); one more behind than beside or above goes to the bottom, as on a radar. This applies to 3D voices and to radio lines whose speaker unit was found.
- **Voices with no position** (the radio, which is how the game plays all its dialogue): the line goes under the
  unit that says it when the game has one (`src/common/speakers.cpp`, the `gpu::g_speaker_locator` hook). The
  speaker is the sound name's last word (`sh_sc1_race_006_eddie`: eddie; nathan is the player, `player0`), looked
  up among the mission's units by name (the world `[[0x3219C8]+0x104]`, its sorted object list at `+0x8D8`, names
  at object+0x6C); a unit's position is its model's node, `[[unit+0x118]+0x3C]+0x68`. A speaker with no unit
  (Eddie's race calls, the militia) keeps the line at the bottom, stacked as classic subtitles.
- **Overlap and motion:** lines are pushed apart vertically, fade in and out, and their anchors are smoothed.

## The game's fonts

The text uses the game's own `.bmf` bitmap fonts, decoded from `D:\fonts.zip`:

- Gill Sans 19 (`gillsans19normal.bmf`) for the text;
- Impact 24 (`impact24Normal.bmf`) for the speakers' names.

Both cover ASCII, Latin-1, Œ/œ, curly quotes, „, • and €, so German and French display properly. They are scaled from the console's 480 lines and have a dark rim.

The fonts are small, so they are not magnified by the GPU (that gave blurry stairs, and shimmer when shrunk). The glyph atlas is drawn at the size the text is shown at: each glyph is resampled (Catmull-Rom), then its edge is sharpened to a one-pixel antialiased ramp. Glyphs sit on whole pixels. When the window, the Size setting or the DPI changes the text size, the atlas is drawn again, at most twice a second. The log line is `subtitles: the glyphs drawn at Nx the font's size`.

The format, as decoded:

- **Header:** `"TN"`, u16 version 2, u16 glyph count, u16 range count, u16 first code. Then u8 line height at byte 10 and the ascent at byte 15.
- **Offset table:** one u32 offset per glyph.
- **Character map:** ranges of 16-code blocks (u16 first block, u16 count, u16 first entry). Then one entry per block (u16 first glyph, u16 mask, bit 0 first), in Unicode.
- **Glyph:** u8 height, width, advance, x offset, s8 top above the baseline. Then its coverage, row by row, as 4-bit tokens with the low nibble first:
  - `0 v` is one pixel of coverage v.
  - `0 0` flips the run colour.
  - `n` is a run of n pixels in the run colour, which starts clear and flips after each run. A 15 adds the next token to the run.

All glyphs of the four fonts checked decode exactly.

## Settings

| Setting | Default | Range | Meaning |
|---|---|---|---|
| `subtitles` | on | on / off | Subtitles on or off. |
| `subtitles_language` | `auto` | `auto`, `en`, `de`, `fr` | Which subtitle file to use; `auto` follows the voice language. |
| `subtitles_positional` | on | on / off | Lines at their source, or on the edge toward it; off puts every line at the bottom. |
| `subtitle_speaker_names` | on | on / off | The speaker's name over the line. |
| `closed_captions` | off | on / off | Captions for sound effects, places' sounds and scenes' effects. |
| `ui_captions` | on | on / off | With `closed_captions`, captions for menu clicks, pickups and scoring. |
| `music_captions` | on | on / off | A caption as each music track starts. |
| `subtitle_size` | 100% | 50–300% | Text size. At 100% a line of text is 2.6% of the picture's height (28 px at 1080 lines, 56 px at 2160), with a floor of 15 px at 96 DPI scaled by the monitor's DPI (per-monitor DPI aware). |
| `subtitle_background` | 55% | 0–100% | Opacity of the box behind a line. |

The log shows:

- the archives and bundles indexed (`subtitles: <file> indexed (cached), N sounds…`);
- the cues loaded;
- how the first lines were placed (`subtitles: <key> at its source / on the edge / at the bottom (3D…, listener N from the camera)`).
