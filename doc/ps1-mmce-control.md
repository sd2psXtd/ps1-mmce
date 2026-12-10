# MMCE control commands and game ID transmission

Commands `0x20`–`0x27` on the memory card bus (address byte `0x81`) identify an
MMCE device, tell it which game is running, and switch its virtual cards. The
normative description is the community specification
[PS1 Game ID transmission](https://gitlab.com/chriz2600/ps1-game-id-transmission),
which MemCard PRO, sd2psXtd and PS1Digital implement. This page documents how
this library implements it and the variations it accepts. The filesystem
command `0x28` is described separately in [ps1-mmce-fs.md](ps1-mmce-fs.md).

All frames start at the standard rate (reload `0x88`); the device ACKs every
byte except the last. In the tables, OUT is the console's byte and IN the
device's reply on the same clock.

## Library API

| Command | Name | Library call |
|---|---|---|
| `20` | Ping | `mmce_control_command(bus, slot, MMCE_PING)` |
| `21` | Game ID | `mmce_set_game_id(bus, slot, id)`; `mmce_game_id_from_cnf()` |
| `22` | Previous channel | `mmce_control_command(..., MMCE_PREVIOUS_CHANNEL)` |
| `23` | Next channel | `mmce_control_command(..., MMCE_NEXT_CHANNEL)` |
| `24` | Previous card | `mmce_control_command(..., MMCE_PREVIOUS_CARD)` |
| `25` | Next card | `mmce_control_command(..., MMCE_NEXT_CARD)` |
| `26` | Card name | `mmce_get_card_name(bus, slot, out)` |
| `27` | Reset signal | `mmce_control_command(..., MMCE_RESET)` |

## 21 — Game ID

| Offset | OUT | IN | |
|---:|---|---|---|
| 0 | `81` | `XX` | Memory card bus |
| 1 | `21` | `00` | Game ID |
| 2 | `00` | `00` | Reserved |
| 3 | Length N | `00` | `strlen + 1`: the terminating NUL is counted |
| 4 … 3+N | ID bytes, then `00` | Previous OUT byte | The first data byte is answered with N |

The ID is the complete `BOOT` value of the disc's `SYSTEM.CNF`, mount prefix
and path included, e.g. `cdrom:\SLUS_000.03;1`. The device derives the title ID
(`SLUS-00003`) itself and may switch to that game's memory card; a different card
can appear in the slot shortly afterwards. A frame is at most 256 bytes, so the
ID is at most 251 characters (`MMCE_GAME_ID_MAX`).

`mmce_set_game_id()` sends the NUL and checks the echo of every data byte.
Passive bus listeners such as PS1Digital read the same frame without answering;
a sender that only targets them can ignore the resulting reply error.
`mmce_game_id_from_cnf()` returns the `BOOT` value exactly as written.

## Ping, switch commands and reset

| Offset | OUT | IN: ping | IN: switch `22`–`25` | IN: reset `27` |
|---:|---|---|---|---|
| 0 | `81` | `XX` | `XX` | `XX` |
| 1 | Command | `00` | `00` | `00` |
| 2 | `00` | `00` | `00` | `00` |
| 3 | `00` | `00` | `00` | `00` |
| 4 | `00` | `27` (card present) | `20` (success) | `00` |
| 5 | `00` | `FF` | `FF` | `FF` |

These are the replies of the sd2psXtd firmware. The library also accepts the
shorter shapes that appear in descriptions and older firmware: a switch command
answered `20 FF` at offsets 3–4, and a reset answered `FF` at offset 4 or
`20 FF` at offsets 4–5. Switching or resetting may invalidate open filesystem
handles; allow the device time to load the new card before the next request.

## 26 — Card name

| Offset | OUT | IN |
|---:|---|---|
| 0 | `81` | `XX` |
| 1 | `26` | `00` |
| 2 | `00` | `00` |
| 3 | `00` | Length N (`strlen + 1`) |
| 4 … 3+N | `00` | Name bytes, NUL last |

sd2psXtd answers with the base name of the active card image, e.g.
`Card1-1`, `SLUS-00003-1` or `BootCard-1` (folder and channel).
`mmce_get_card_name()` keeps at most 63
characters and replaces non-printable bytes with `?`.
