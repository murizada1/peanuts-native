"""The host's HLE_FORCE declarations (the .c files of HOST_DIRS) as the kinds the 32-bit bridge places arguments by (engine/host/a32/a32_bridge.c).

A declaration is HLE_FORCE(_BIG)?("<64-bit name>", "<why>", <return type>, <C name>, <parameters>). Each C type becomes one letter:
  v  void (a return)                         w  a 32-bit or smaller integer (int, unsigned, uint32_t, Result, bool, uint8_t, ...)
  x  a 64-bit integer (uint64_t, int64_t)    z  a word as wide as a pointer (size_t, long, uintptr_t): 32 bits in a 32-bit guest
  f  float                                   d  double
  p  a pointer                               q  a pointer to a z (size_t *): the host writes 8 bytes
  Q  a pointer to an x (uint64_t *)          r  a pointer to a pointer (void **): the host writes 8 bytes
  A  an array of pointers the function reads (T * const *), counted by the nearest int before it: widened to 8-byte pointers
  B  the same, counted by the parameter right after it
  S  an array of NVNshaderData ({buffer address, control pointer}) the function reads, counted the same way: its control pointers widened
  E  an array for nvnProgramSetShadersExt: a 32-bit game's are plain NVNshaderData, the host's shader_data_ext adds an extension word (0)
  M  an array of NVNmappingRequest ({physical pool, offsets, size, storage class}), counted the same way: its pool pointers widened
  F  a function pointer (a parameter): a guest function the host may call, given as a thunk
  X  (a return) an 8-byte struct the host declares as a 64-bit integer (STRUCT_RETURNS): a 32-bit guest has it written to memory
  Y<n>  (a return) a struct of n bytes (STRUCTS): in x0 and x1, or at x8 when over 16; a 32-bit guest has it written to memory
  y  a 16-byte struct by value (STRUCTS): four words of the guest's, two of the host's registers
  b  (a return) bool or uint8_t: zero-extended from its low byte
  .  the ... of a variadic function          ?  anything else (a struct by value, an unknown type name): the bridge refuses it
A name declared twice (#if branches) with other kinds gets '?' for its return and parameters.

Usage: python3 -m a32.hostsigs <out.h> [<dir>...]   (CMake runs it for the Android host; no dir: HOST_DIRS, so the table follows the host as it is)
"""
import re
import sys
from pathlib import Path

W = {'int', 'unsigned', 'unsigned int', 'signed', 'signed int', 'uint32_t', 'int32_t', 'Result', 'bool', '_Bool', 'char', 'signed char', 'unsigned char',
     'uint8_t', 'int8_t', 'uint16_t', 'int16_t', 'short', 'unsigned short', 'short int', 'unsigned short int'}
X = {'uint64_t', 'int64_t', 'long long', 'unsigned long long', 'long long int', 'unsigned long long int'}
Z = {'size_t', 'ssize_t', 'long', 'unsigned long', 'long int', 'unsigned long int', 'uintptr_t', 'intptr_t', 'ptrdiff_t', 'off_t'}
HEAD = re.compile(r'\bHLE_FORCE(?:_BIG)?\(\s*((?:"[^"]*"\s*)+),\s*(?:(?:"(?:[^"\\]|\\.)*"|\w+)\s*)+,')   # the why: strings and macros (WHY "...")
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/', re.S)
QUAL = re.compile(r'\b(const|volatile|struct|enum|union|restrict|__restrict)\b')


def _base(t):
    return ' '.join(QUAL.sub(' ', t).split())


# the folders whose .c files hold HLE_FORCE declarations a 32-bit game's calls may reach (relative to the repository; CMake passes the same)
HOST_DIRS = ('engine/host', 'engine/gfx', 'engine/gfx/nvn', 'engine/peanuts')
TYPEDEF_PTR = re.compile(r'typedef\s[^;{}]*?(?:\(\s*\*\s*(\w+)\s*\)\s*\([^;]*\)|\*\s*(\w+))\s*;')


def pointer_typedefs(src):
    """the names src's typedefs make pointers → 'F' for a function's (typedef R (*name)(...);), 'p' for another's (typedef T *name;)"""
    return {a or b: 'F' if a else 'p' for a, b in TYPEDEF_PTR.findall(src)}


# The host functions whose uint64_t is a struct in the SDK's headers (LanguageCode, CalendarTime, PosixTime, TimeSpan, ErrorCode, AppletResourceUserId): AAPCS64 returns
# 8 bytes in x0 either way, AAPCS32 a struct over 4 bytes in memory, at an address the caller gives before the parameters. The mangled name does not tell
STRUCT_RETURNS = {'_ZN2nn2oe18GetDesiredLanguageEv', '_ZN2nn8settings12LanguageCode4MakeENS0_8LanguageE', '_ZN2nn2oe25GetProgramTotalActiveTimeEv',
                  '_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE', '_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE',
                  '_ZN2nn4time23StandardUserSystemClock3nowEv', '_ZN2nn4time48CalculateStandardUserSystemClockDifferenceByUserERKNS0_13ClockSnapshotES3_',
                  '_ZN2nn5codec47GetHardwareOpusMultiStreamDecoderProcessingTimeEPKNS0_34HardwareOpusMultiStreamDecoderTypeE',
                  '_ZN2nn6applet23GetAppletResourceUserIdEv', '_ZNK2nn2ec19ShopServiceAccessor13AsyncResponse12GetErrorCodeEv'}
# the host's structs passed or returned by value: as a parameter, as a return (their bytes). A 32-bit game's have the same layout: none holds a pointer or a size_t
STRUCTS = {'NVNseparateTextureHandle': ('x', 'X'), 'NVNseparateSamplerHandle': ('x', 'X'), 'cv_sync': ('y', 'Y16'), 'cv_pref': ('?', 'Y24'), 'os_format': ('?', 'Y12'),
           'os_stats': ('?', 'Y24'), 'chat_uid_t': ('y', 'Y16')}
NARROW = {'bool', '_Bool', 'uint8_t', 'unsigned char', 'char'}   # returned zero-extended to a word in a 32-bit guest: 'b'


def kind(param, ret=False, pointers=None, aliases=None):
    """one C parameter (with or without its name) or return type → its letter; pointers: typedef names that are pointers; aliases: typedef
    names → the type they stand for"""
    p = ' '.join(param.split())
    if p and aliases:
        w = _base(p).split()[0]
        if w in aliases: p = re.sub(r'\b%s\b' % w, aliases[w], p, count=1)
    if p and pointers and _base(p).split()[0] in pointers and '*' not in p:   # a typedef'd pointer, by value
        return 'p' if ret else pointers[_base(p).split()[0]]
    if ret and _base(p) in NARROW: return 'b'
    if p == '...': return '.'
    if ret and _base(p) == 'void': return 'v'
    if '(' in p: return 'p' if ret else 'F'                       # a function pointer: one the host may call
    if re.search(r'\[[^\]]*\]\s*$', p): return 'p'                # an array parameter is a pointer
    stars = p.count('*')
    if stars:
        if stars > 1: return 'r'
        pointee = _base(p[:p.index('*')])
        return 'q' if pointee in Z else 'Q' if pointee in X else 'p'
    b = _base(p)
    words = b.split()
    if not ret and len(words) > 1 and words[-1] not in ('int', 'long', 'char', 'short', 'unsigned', 'signed'):
        b = ' '.join(words[:-1])                                  # drop the parameter's name
    if b in W: return 'w'
    if b in X: return 'x'
    if b in Z: return 'z'
    if b == 'float': return 'f'
    if b == 'double': return 'd'
    return STRUCTS[b][ret] if b in STRUCTS else '?'


ARRAY = re.compile(r'\*\s*const\s*\*\s*\w*\s*$')   # T * const * [name]: an array of pointers the function reads
STRUCT_ARRAYS = {'NVNshaderData': 'S', 'NVNmappingRequest': 'M', 'shader_data_ext': 'E'}   # NVN's structs with a pointer in them (the host's layout: a32_bridge.c's g_structs)
STRUCT_ARRAY = re.compile(r'\b(' + '|'.join(STRUCT_ARRAYS) + r')\s*\*\s*\w*\s*$')


def _arrays(params, kinds):
    """'A' for each array of pointers (T * const *) after an int that counts it: the bridge widens it to 8-byte pointers"""
    ks = list(kinds)
    for i, p in enumerate(params):
        if ks[i] == 'r' and ARRAY.search(' '.join(p.split())): ks[i] = 'A' if 'w' in ks[:i] else 'B' if ks[i + 1:i + 2] == ['w'] else 'r'
        m = STRUCT_ARRAY.search(' '.join(p.split()))
        if ks[i] == 'p' and m and 'w' in ks[:i]: ks[i] = STRUCT_ARRAYS[m.group(1)]
    return ''.join(ks)


def _split(args):
    out, depth, cur = [], 0, ''
    for c in args:
        if c in '([': depth += 1
        elif c in ')]': depth -= 1
        if c == ',' and depth == 0: out.append(cur); cur = ''
        else: cur += c
    out.append(cur)
    return [a.strip() for a in out]


DEFINE = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)\(([^)]*)\)((?:[^\n]*\\\n)*[^\n]*)', re.M)


def _macros(src):
    """(comment-free) src's declarations made by its own macros: the body of each use of a macro whose body has HLE_FORCE, its parameters put in (#p a string, ## a paste)"""
    out = []
    for m in DEFINE.finditer(src):
        name, params, body = m.group(1), [x.strip() for x in m.group(2).split(',')], m.group(3).replace('\\\n', ' ')
        if 'HLE_FORCE' not in body: continue
        for u in re.finditer(r'\b%s\(' % re.escape(name), src[m.end():]):
            i = j = m.end() + u.end(); depth = 1
            while depth and j < len(src):
                depth += {'(': 1, ')': -1}.get(src[j], 0); j += 1
            args = _split(src[i:j - 1])
            if params[-1] == '...': args = args[:len(params) - 1] + [', '.join(args[len(params) - 1:])]
            if len(args) != len(params): continue
            val = dict(zip([p if p != '...' else '__VA_ARGS__' for p in params], args))
            out.append(re.sub(r'(?<!#)#[ \t]*(\w+)|\b\w+\b', lambda w: '"%s"' % val[w.group(1)] if w.group(1) in val else val.get(w.group(0), w.group(0)),
                              body).replace('##', ''))
    return out


def scan(dirs, aliases=None):
    """every HLE_FORCE declaration of the .c files of dirs → sorted [(name, return kind, parameter kinds)]; aliases: kind's"""
    seen, pointers, srcs = {}, {}, []
    for d in dirs:
        for f in sorted(Path(d).glob('*.[ch]')):
            src = COMMENT.sub(' ', f.read_text(encoding='utf-8', errors='replace'))
            pointers.update(pointer_typedefs(src))
            if f.suffix == '.c': srcs.append(f.read_text(encoding='utf-8', errors='replace'))
            if f.suffix == '.c': srcs += _macros(src)
    for src in srcs:
        for m in HEAD.finditer(src):
            i, depth, j = m.end(), 1, m.end()
            while depth and j < len(src):
                depth += {'(': 1, ')': -1}.get(src[j], 0); j += 1
            parts = _split(COMMENT.sub(' ', src[i:j - 1]))
            if len(parts) < 3: continue
            ret, params = kind(parts[0], ret=True, pointers=pointers, aliases=aliases), parts[2:]
            ps = '' if params == ['void'] or params == [''] else _arrays(params, ''.join(kind(p, pointers=pointers, aliases=aliases) for p in params))
            name = ''.join(re.findall(r'"([^"]*)"', m.group(1)))   # "a" "b": one string
            if ret == 'x' and name in STRUCT_RETURNS: ret = 'X'
            if name in seen and seen[name] != (ret, ps): seen[name] = ('?', '?')
            else: seen.setdefault(name, (ret, ps))
    return sorted((n, r, p) for n, (r, p) in seen.items())


# NVN: the functions the host gives a game by name (nvnBootstrapLoader / nvnDeviceGetProcAddress), declared in the generated prototypes
NVN_PROTOS, NVN_HEADER = 'engine/gfx/nvn/nvn_protos.h', 'engine/gfx/nvn/include/nvn.h'
PROTO = re.compile(r'^typedef\s+(.+?)\s*\(\*NVNT_(\w+)\)\((.*)\);\s*$', re.M)
ENUM = re.compile(r'typedef\s+enum\s*\w*\s*\{[^}]*\}\s*(\w+)\s*;')
SCALAR = re.compile(r'^typedef\s+([\w ]+?)\s+(NVN\w+)\s*;', re.M)


def _nvn_types(header):
    """nvn.h → (aliases, pointers): enums are ints, scalar typedefs their type; callback typedefs function pointers"""
    header = COMMENT.sub(' ', header)
    aliases = {n: 'int' for n in ENUM.findall(header)}
    aliases.update((n, t) for t, n in SCALAR.findall(header) if t != 'struct')
    return aliases, pointer_typedefs(header)


IMPL = re.compile(r'^NVN(?:_NOPROTO)?\(\s*(\w+)\s*,', re.M)


def scan_nvn_impl(srcs, header):
    """the host's NVN implementations (NVN(name, ret, params) and NVN_NOPROTO(...) in srcs) → sorted [(name, return kind, parameter kinds)]"""
    aliases, pointers = _nvn_types(header)
    out = {}
    for src in srcs:
        src = COMMENT.sub(' ', src)
        for m in IMPL.finditer(src):
            i, depth, j = m.end(), 1, m.end()
            while depth and j < len(src):
                depth += {'(': 1, ')': -1}.get(src[j], 0); j += 1
            parts = _split(src[i:j - 1])
            if len(parts) < 2 or parts[0] == '...': continue   # the macro's own definition
            ret, params = parts[0], parts[1:]
            ps = '' if params in (['void'], ['']) else _arrays(params, ''.join(kind(x, pointers=pointers, aliases=aliases) for x in params))
            out[m.group(1)] = (kind(ret, ret=True, pointers=pointers, aliases=aliases), ps)
    return sorted((n, r, p) for n, (r, p) in out.items())


def nvn_sigs(root):
    """every NVN name the host gives: its implementation's kinds, else its prototype's, else four words in and one out (an empty or unimplemented
    function's: it returns 0)"""
    header = (Path(root) / NVN_HEADER).read_text()
    impl = scan_nvn_impl([f.read_text(encoding='utf-8', errors='replace') for f in sorted((Path(root) / 'engine/gfx/nvn').glob('*.c'))], header)
    have = {n for n, _, _ in impl}
    protos = [s for s in scan_nvn((Path(root) / NVN_PROTOS).read_text(), header) if s[0] not in have]
    return with_names(impl + protos, (Path(root) / NVN_NAMES).read_text().split())


def scan_nvn(protos, header):
    """nvn_protos.h and nvn.h → sorted [(name, return kind, parameter kinds)]: enums are ints, scalar typedefs their type, callbacks pointers"""
    aliases, pointers = _nvn_types(header)
    out = []
    for ret, name, params in PROTO.findall(protos):
        ps = _split(params)
        ps = '' if ps in (['void'], ['']) else _arrays(ps, ''.join(kind(x, pointers=pointers, aliases=aliases) for x in ps))
        out.append((name, kind(ret, ret=True, pointers=pointers, aliases=aliases), ps))
    return sorted(out)


NVN_NAMES = 'engine/gfx/nvn/names.txt'   # every name the host gives (nvn_lookup), with a prototype or not


def with_names(sigs, names):
    """sigs and each name not in them, as four words in and one out: the host's empty and unimplemented functions take anything and return 0"""
    have = {n for n, _, _ in sigs}
    return sorted(sigs + [(n, 'w', 'wwww') for n in names if n and n not in have])


def _table(name, sigs):
    return [f'static const a32_hostsig {name}[] = {{'] + [f'    {{"{n}", "{r}", "{p}"}},' for n, r, p in sigs] + ['};']


def c_header(sigs, nvn=()):
    lines = ['/* Generated by packer/a32/hostsigs.py from the host\'s HLE_FORCE declarations and NVN\'s prototypes: do not edit. */', '#pragma once',
             'typedef struct { const char *name, *ret, *params; } a32_hostsig;']
    lines += _table('a32_hostsigs', sigs) + _table('a32_nvnsigs', nvn or [('', '?', '?')]) + ['']   # never an empty array
    return '\n'.join(lines)


def main(argv):
    if len(argv) < 2: sys.exit(__doc__)
    root = Path(__file__).resolve().parents[2]
    text = c_header(scan(argv[2:] or [root / d for d in HOST_DIRS], _nvn_types((root / NVN_HEADER).read_text())[0]),   # no folders given: HOST_DIRS of this repository
                    nvn_sigs(root))
    out = Path(argv[1])
    if not out.is_file() or out.read_text() != text: out.write_text(text)


if __name__ == '__main__':
    main(sys.argv)
