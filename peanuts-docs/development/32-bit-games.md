# Porting a 32-bit game

Some Switch games are 32-bit ARM (AArch32) programs. They run through one shared translator: [packer/a32](../../packer/a32/README.md) turns the game's code into
ARM64 code during Prepare, and [engine/host/a32](../../engine/host/a32) runs it beside the host every 64-bit game uses. A port is a profile and a kit, as for any other
game. No game needs a translator, a loader or a graphics layer of its own. When something is missing, add it to the shared one, so that the next game has it too.

## Is it a 32-bit game?

`main.npdm` says so: bit 0 of the byte at 0xC is clear. The update counts, not the base: a game can change with an update.

```sh
cd packer && python3 -m a32.survey <exefs folder>
```

The first line reads `is64 False` for a 32-bit game. The rest lists its modules, relocation types and instructions. Keep the output outside the repository.

## The way through

1. **Dump and survey** the game as [NEW-GAME.md](NEW-GAME.md) says. The shader split, the profile and the kit are the same as a 64-bit game's.
2. **Translate on a PC** before anything runs on a phone. Each module takes seconds to a few minutes:

   ```sh
   cd packer && python3 -m a32 <exefs folder>/main <out folder>
   ```

   Read `main.a32.log` ([the lines that matter](#what-the-translation-log-says)). Do the same for `sdk` and each `subsdk`.
3. **Write the kit.** `[abi] needs` names `arch.a32`, so an app without the translator does not offer it, and `min_app` is the first release that has it
   ([pnk-kits.md](pnk-kits.md), "What a kit needs of the app").
   Then prepare and play the game from the `.pnk` itself (**Settings › App › Build kits › Import a file**), in an app that does not know the game. An app that knows it hides what
   the kit lacks, and a pack made on a PC skips the phone's own steps. The `option` rows of a kit that is not signed are left out.
4. **Run it on a phone** and read the log from the top. A 32-bit game's lines start with `a32:`. The first ones say how much memory it got, the last one why it stopped
   ([below](#why-it-stopped)).
5. **Fix what is missing in the shared part**, with a test that needs no game ([below](#adding-to-the-shared-part)).

## What is covered

| Part | State |
|---|---|
| ARM, VFP and NEON instructions | Every one the Switch's cores run in user mode, checked against a reference CPU on random instructions. Left out: privileged ones, `SWP`, big-endian data, ARMv8.1 and later |
| Thumb-2 | Whole functions, found by calls and by any odd address the module holds |
| System calls | The kernel's AArch32 convention for all of them; memory, threads and events served |
| Host functions (`HLE_FORCE`) and NVN | All of them can be called (`t_a32_bridge` fails when a new one cannot) |
| Sound | The audio renderer of 32-bit SDK 4.4 and of the later ones seen so far, `audout`, the movie decoder |
| Threads | Pausing them, their registers for a garbage collector, reuse of an ended thread's memory |
| Shared fonts, local time, notification events, the software keyboard | In the 32-bit layout, in memory the game can read. The keyboard's text check callback is not made |
| Vulkan or OpenGL in the game itself | Not covered. The game stops at its first `vk` or `gl` call, which the log names |
| NROs, and mods that bring one | Not translated: Prepare stops and names the file |
| Name resolution (`GetAddrInfo`) | Answers that there is no network |
| Mods that patch code (`.ips`, `.pchtxt`) | Applied to the module before it is translated (**Build with mods**). A mod with modules of its own is refused |
| Cheats | Not applied: they write to the game's own code and data addresses. `option_patch` can make a function return at once |

## Memory

The game sees the phone's own addresses, so everything it uses lies below 4 GB, and its heap is the largest free range there. How large that is depends on the phone's
Android, not on its RAM. The log has it: `a32: heap 0x9da00000+0x62400000`.

| Phone | Heap |
|---|---|
| Retroid Pocket Duo | about 1,878 MB |
| AYN Thor (Android 13) | about 1,572 MB |
| Retroid Pocket G2 (Android 15) | about 1,058 MB |

What a game needs is found by trying. Seen so far: Ni no Kuni: Wrath of the White Witch plays with 1,056 MB, Pikmin 3 Deluxe asks for 1,545 MB, New Super Mario Bros. U Deluxe crashes
with 1,604 MB and starts with 1,640 MB, Luigi's Mansion 2 HD needs more than 1,664 MB. A game that gets too little stops within seconds on a null pointer. Say in the kit's
notes what the game needs, and on which phones it was tried. More in [memory.md](../reference/memory.md).

## What the translation log says

| Line | Meaning | What to do |
|---|---|---|
| `undef` with `undef_form` | Reached words no emitter takes. A few hundred in a large module are data the walk ran into: forms with `pc` as an operand, `LDRD` with an odd register | A form that a compiler writes, many times: add its emitter |
| `thumb_left_out` | A Thumb function with a form `thumb.py` does not know, and the form | Add the form. Address `0x1` is no function: a relocation of zero |
| `unbounded_table_jumps` | Table jumps whose size was not found. Their cases are translated all the same | Nothing |
| `undecoded_stops` | Walks that met a word that is no instruction | Nothing, unless the game stops at one of them |

## Why it stopped

The last `a32:` lines name the reason and the place as `module+offset`.

| Reason | What happened | Where to look |
|---|---|---|
| `BRIDGE` | A host function could not be called. The line above says why | `packer/a32/hostsigs.py` (its type), or no module defines the name: a library the host does not replace yet |
| `UNDEF` | An instruction without a translation, or the game's own trap | `undef_form` in the translation log; `Break` lines before it mean the game gave up on purpose |
| `THUMB` | A Thumb function that was left out | `thumb_left_out` |
| `MISS` | A jump to an address with no code: often a null function pointer | The guest stack in the crash report |
| `SVC_UNHANDLED` | A system call nobody serves | `engine/host/a32/a32_os.c` |
| `no room below 4 GB` | The phone has no range left for the module, a stack or the heap | [Memory](#memory) |
| A crash report with `the crash is in a host function the game called` | The host read or wrote a struct in the 64-bit layout, or handed over memory the game cannot reach | The next section |

`DM_A32_WHERE=5` logs every 5 seconds where each of the game's threads is.

`[RED] audren: no DeviceSink ... the game will have no sound` near the start is no verdict on a 32-bit game's sound: its first lists can come before the sink does.

## Adding to the shared part

A 64-bit game must run exactly as before. Everything for a 32-bit game is behind `dm_guest_ptr4` or a hook that stays empty.

- **A host function with a type of its own.** The bridge places arguments by the C types of the `HLE_FORCE` declaration. A struct passed or returned by value goes into
  `STRUCTS` in `hostsigs.py` with its size. `t_a32_bridge` names what is missing.
- **A pointer the host hands out** (an event, a text, a table). Return `dm_for_guest(&slot, own, size)` (`dm.h`): the host's own object for a 64-bit game, a copy below 4 GB for
  a 32-bit one. A large block comes from `dm_guest_low_keep`.
- **A struct of the game's with a pointer or a `size_t` in it.** Both are 4 bytes in a 32-bit game, so every field behind them moves. Read it by `dm_guest_ptr4`.
  The game's own `sdk` has the layout: the function the host replaces is still in it, and its stores show each field's place.
- **Reading an offset off the SDK's code.** `guest_sym` gives something to call, not the code. `dm_guest_code` gives the code, which is ARM code.
- **Calling the game's own function.** `guest_sym` gives a function that takes up to eight words and returns one. There is no place for floats or 64-bit integers yet.
- **What the translation and the runtime agree on** (a register, a table entry, a file's header): raise `A32_FORMAT` in `module.py` and `FORMAT` in `a32_rt.c` and `a32_load.c` together. An app
  still starts a game an earlier one built, and only that number stops one that no longer fits.
- **A step of the app that looks at a module's files.** A 32-bit module has `<module>.a32code` and `<module>.a32table`, and no `<module>.fixups.tsv`.
- **An instruction.** One emitter in `packer/a32/emit_*.py` and a case in `packer/tests/test_a32_translate_*.py`, which compares it with Unicorn on random states. A pattern the
  tables lack goes into `decode.py`, not into `arm_table.py`.

Tests without a game: `packer/tests/test_a32_*.py` (with Unicorn and Capstone installed, else they are skipped), and `t_a32_bridge`, `t_a32_os` and `t_a32_reach` in
`engine/host/tests`. On a phone: `engine/host/a32/test/build.sh`.

A change to the translator is also checked on a real module: translate it before and after, and compare the two outputs. Only the instructions meant to change may differ.
