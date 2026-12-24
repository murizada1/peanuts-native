# a32: ahead-of-time translation of 32-bit (AArch32) Switch code

32-bit Switch games cannot run the way Peanuts Native runs 64-bit ones (the code patched a little and executed
directly): the instruction set differs and every pointer is 4 bytes. This package translates a 32-bit module's ARM-mode
code into AArch64 machine code ahead of time, during the app's own Prepare step on the phone, so the game runs as native
code with no JIT and no PC step. It is standard-library Python so that it runs in the phone's Python; tests use Unicorn
and Capstone on a PC and skip without them.

- `arm_table.py`: the A32, VFP and ASIMD instruction patterns, ported from dynarmic (0BSD, `DYNARMIC-LICENSE.txt`); the
  upstream commit is in the file's header. Not edited by hand.
- `decode.py`: the decoder, with dynarmic's matching order.

- `thumb.py`: Thumb-2 functions, entered by `blx <imm>` or through any odd address the module holds (a symbol, a relocation, a literal). Each instruction becomes
  the A32 one that does the same. A function with a form it does not know stays out alone; calling it stops the game with its address in the log, and
  `<name>.a32.log` lists it with the form (`thumb_left_out`).

## Decoder coverage

Against Capstone on 100,000 random words, every word Capstone takes that this decoder does not is either a compare with
nonzero bits in its should-be-zero destination field, a privileged LDM/STM with `^`, or another encoding with nonzero
should-be-zero (or zero should-be-one) bits. dynarmic rejects those by design and compilers do not emit them; the bar is
zero undecoded words in the code a game actually reaches. `decode.py` adds the patterns dynarmic leaves out (`_SHA1`, `_NEON`, `_PLI`).

Every instruction Unicorn's ARMv8 CPU runs in user mode is translated, but `SWP`, forms with an unpredictable operand and those of ARMv8.1 and later.

## Output files (format 2, `module.A32_FORMAT`)

`python3 -m a32 <module> <out dir>` writes, per module, four files. All integers are little-endian u32. Guest
addresses are module offsets (module base 0); host addresses are offsets into the code blob. The loader adds both bases.

`<name>.a32code`: a 32-byte header (`A32C`, format, `code_lo`, code size, reloc count, table count, 8 zero bytes), the
code blob, then the relocation list.
- The blob starts with the 16-byte exit veneer `ldr x16, #8; br x16; .quad 0`. Every exit branches to it. The loader
  writes the host exit stub's address into the quad.
- A second veneer of the same form follows at 16. Every indirect branch (a return, a call through a register, a table
  jump) puts the guest address in w15 and branches to it. Its quad gets the address of the host's jump stub
  (`a32_jump_stub`, `engine/host/a32/a32_entry.S`).
- Each relocation is the blob offset of a `movz`+`movk` pair that holds a guest address. The loader adds the module's
  load address to the 32-bit value the pair encodes (`module.rebase` is the reference).

`<name>.a32table`: a 16-byte header (`A32T`, format, `code_lo`, count), then one entry per text word from `code_lo`. An
entry is the blob offset of that word's translation, or 0 when it has none. The jump
stub reads the table through `a32_index` (x26), one entry for each 64 KB of guest addresses. An address without a
translation (a host function, an odd address, the end of a call) exits to the host's loop (`engine/host/a32/a32_rt.c`)
with every register saved. x27 is free.

`<name>.a32image`: the guest image the host maps at the module's load address. A 72-byte header (`A32I`, format,
image size, bss size, then offset and size of text, read-only data and data, then the 32-byte build ID), then text,
read-only data and data at their module offsets. bss follows the image in memory and is zero.

`<name>.a32.log`: tab-separated lines with these keys:
- `coverage`: translated text words over all text words.
- `undef` / `undef_form`: reached words with no emitter, by form. Each becomes an `Exit.UNDEF` at run time.
- `thumb`: odd targets found that are not translated; `thumb_translated`, `thumb_left_out`: the functions that are, and those that are not with why.
- `unbounded_table_jumps`: table jumps whose bound was not found. Their cases are translated with the other words the walk
  did not reach (`module.leftovers`).
- `undecoded_stops`: walks that met a word no pattern takes.
- `seconds`: wall time.

## Pattern letters

A letter that appears in two separate runs of a pattern becomes one field, the runs concatenated with the most
significant first. dynarmic's own matcher splits such runs into separate arguments instead. Three patterns do this, and
their emitters split the field back: VMAX/VMIN (integer), where `m` is Vd:Vm; VLD (all lanes), where `n` is Rn:count-1;
and VRINT{A,N,P,M}/VCVT{A,N,P,M}, where `m` is rm:Vm.
