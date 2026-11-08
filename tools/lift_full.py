#!/usr/bin/env python3
"""
lift_full.py - lift TGX.EXE (Treasure Galaxy!, DOS, The Learning Company 1994) to C.

Forked from FlapjackRetro/outnumbered-recomp (itself from operation-neptune-recomp).
TGX.EXE is a plain (unpacked) Borland C++ 1991 large-model MZ, lifted in
image-offset space (file offset - header size), so a seg:off far target maps to
seg*16+off.

What this does:
  * decodes every function the analyzer found in the code region; the code
    region runs up to DGROUP (startup `mov dx, 2B33h`), past largemodel16's
    guess, which stops inside the last modules (Sound Blaster library)
  * lifts the Borland c0 startup (image 0 .. first function) as fn_00000, and
    its near-call targets as their own functions
  * recovers each function's code segment (needed for near-call wrap fixing)
  * resolves `jmp cs:[bx+table]` switches, forces starts for far/near targets
    the analyzer missed, and feeds back runtime dispatch misses
    (work/tgx_misses.txt)
  * writes chunked C into gen/ (git-ignored) and prints a lift report

Usage:  PCRECOMP_HOME=/path/to/pcrecomp python3 tools/lift_full.py [path/to/TGX.EXE]
"""
import bisect
import collections
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def _pcrecomp_home():
    env = os.environ.get("PCRECOMP_HOME") or os.environ.get("PCRECOMP")
    for c in ([env] if env else []) + [os.path.join(ROOT, "..", "pcrecomp")]:
        if c and os.path.isdir(os.path.join(c, "tools", "disasm")):
            return os.path.abspath(c)
    raise SystemExit("Set PCRECOMP_HOME to your checkout of "
                     "https://github.com/sp00nznet/pcrecomp")


TOOLS = _pcrecomp_home()
sys.path.insert(0, os.path.join(TOOLS, "tools", "disasm"))
sys.path.insert(0, os.path.join(TOOLS, "tools", "lift"))
import analyze            # noqa: E402
import largemodel16 as lm  # noqa: E402
import lift16             # noqa: E402
from decode16 import Decoder, OpType  # noqa: E402
from lift16 import Lifter  # noqa: E402
import decode16  # noqa: E402

# Borland's INT 3Ch segment-override byte: the top two bits are CS=0, SS=1,
# DS=2, ES=3. pcrecomp's table has DS and ES swapped, which sent every float
# access through an `les` pointer (`fstp qword es:[bx]`) to DS instead.
# Evidence: `les bx,[bp+6]; int 3Ch, 0DDh,5Fh,16h` (39 sites) and
# `mov bx,sp; int 3Ch, 59h,3Fh` (fnstcw ss:[bx]).
decode16._EMU87_SEG = {0: 'cs', 1: 'ss', 2: 'ds', 3: 'es'}

# ON.EXE's floating point is Borland 8087-emulator code (CD 34..3D + modrm).
# Normalise it to real ESC opcodes, as the emulator does when an 8087 exists.
decode16.EMU87_INTS = True

DEFAULT_EXE = os.path.join(os.path.dirname(ROOT), "TGX.EXE")
OUT = os.path.join(ROOT, "gen")
CHUNK = 60
ENTRY_IMG = 0x0000                      # MZ CS:IP = 0000:0000


def build_segmap(ends, decode, code_end_img):
    """image offset -> the code segment (CS) each function runs under.

    1. A far call/jmp states its target's CS outright (seed).
    2. A near call cannot leave its segment: flood-fill across near edges.
    3. Otherwise take the nearest seeded function below that still fits.
    """
    seg, near = {}, collections.defaultdict(set)
    for s in sorted(ends):
        for i in decode(s):
            o = i.op1
            if i.mnemonic in ("call", "call far", "jmp", "jmp far") and o \
                    and o.type == OpType.FAR:
                seg[(o.far_seg * 16 + o.disp) & 0xFFFFF] = o.far_seg
            elif i.mnemonic == "call" and o and o.type == OpType.REL16:
                t = s + o.disp
                if t in ends:
                    near[s].add(t)
                    near[t].add(s)
    seg[ENTRY_IMG] = 0
    fits = lambda fn, cs: 0 <= fn - cs * 16 < 0x10000
    work = [s for s in seg if s in ends]
    while work:
        a = work.pop()
        for b in near[a]:
            if b not in seg and fits(b, seg[a]):
                seg[b] = seg[a]
                work.append(b)
    # Any far-call target inside the code region states its CS, whether or not
    # the analyzer found a function there (a driver's entry vector at 0x910 is
    # a run of `jmp` stubs, not functions). Seeds outside the code region are
    # data decoded as code and are left out.
    ks = sorted(k for k in seg if (k in ends or k == ENTRY_IMG or 0 <= k < code_end_img)
                and fits(k, seg[k]))

    def cs_of(fn):
        if fn in seg and fits(fn, seg[fn]):
            return seg[fn]
        i = bisect.bisect_right(ks, fn) - 1
        while i >= 0:
            if fits(fn, seg[ks[i]]):
                return seg[ks[i]]
            i -= 1
        return fn >> 4
    print(f"  segments: {sum(1 for s in ends if s in seg)} far-seeded, "
          f"{len(set(cs_of(s) for s in ends))} distinct code segments")
    return cs_of


def jump_tables(data, hdr, insns, cs, lo, hi, io=None, infer=False):
    """Arms of each `jmp word cs:[bx+table]` -- a Borland switch.

    The table is a run of near offsets in the code segment; nothing names the
    arms but this one instruction. The preceding `cmp bx, N` / `jbe` bounds it,
    failing that take entries while they land inside this function. Shapes
    (dinopark found the first two):

      dense:   cmp bx, N / jbe / jmp default / shl bx, 1 / jmp cs:[bx+table]
      sparse:  mov cx, N / mov bx, values / ... / jmp cs:[bx + N*2]
               (bx walks a list of case VALUES; arm offsets follow the values)
      unbounded dense: no cmp at all (`mov bh,0 / shl bx,1 / jmp cs:[bx+t]`,
               a dispatch on a byte the program keeps in range itself)

    The table sits at CS*16 + disp, so a wrong CS reads junk. With infer=True,
    a switch that fails under the supplied CS is retried against every
    paragraph-aligned base up to 64K below the function. A function has one CS,
    so the candidates of all its failing switches are intersected; one survivor
    is taken as the true CS. Candidates must have the table right after the jmp
    or, for a dense switch, anywhere in the function.

    Arms are accepted when they land inside the function ([lo, hi)), not on a
    decoded instruction boundary: the table lives in the code stream, so the
    linear decode runs through it and desyncs. The caller re-decodes around the
    returned table extents and verifies the arms afterwards. An unbounded table
    is cut where the next table starts (tables are laid out back to back).

    Returns (out, inferred, tmap, unbounded):
      out        {jmp instruction address: [absolute arm addresses]}
      inferred   [segment values taken from the tables]
      tmap       {jmp instruction address: (table start, table end)} image offs
      unbounded  set of jmp addresses whose table length was a guess
      bases      {jmp instruction address: the CS*16 its table was read under}
    """
    out, inferred, tmap, unb, pending, bases = {}, [], {}, set(), [], {}

    def arms_at(base, ins, o, bx_imm, cx_imm, bound):
        if bx_imm is not None and cx_imm and o.disp == cx_imm * 2:
            bnd, start = cx_imm, base + bx_imm + o.disp
        else:
            bnd, start = bound, base + o.disp
        arms = []
        for k in range(bnd if bnd else 256):
            a = start + k * 2 + hdr
            if a < 0 or a + 2 > len(data):
                break
            t = base + int.from_bytes(data[a:a + 2], 'little')
            if not (lo <= t < hi):
                break
            arms.append(t)
        # bounded: exact length; unbounded: a run of 3+ (4+ when hunting a base)
        if arms and (bnd is None or len(arms) == bnd) and (bnd or len(arms) >= 3):
            first = base + bx_imm if (bx_imm is not None and cx_imm
                                      and o.disp == cx_imm * 2) else start
            return arms, (first, start + 2 * len(arms)), not bnd
        return None

    for idx, ins in enumerate(insns):
        o = ins.op1
        if ins.mnemonic != 'jmp' or not o or o.type != OpType.MEM:
            continue
        if o.base != 'bx' or o.seg != 'cs':
            continue
        bound = bx_imm = cx_imm = None
        window = insns[max(0, idx - 16):idx]
        for wi, j in enumerate(window):
            if not (j.op1 and j.op1.type == OpType.REG16 and j.op2
                    and j.op2.type in (OpType.IMM8, OpType.IMM16)):
                continue
            reg = repr(j.op1)
            if j.mnemonic == 'cmp':
                # `cmp bx,N` before a `shl bx,1` counts cases; with no shl
                # between it and the jmp, bx is already a byte offset into the
                # word table, so N bytes is N/2 entries (+1: the compiler's
                # jge/ja leaves one spare).
                doubled = any(k.mnemonic == 'shl' and k.op1 and repr(k.op1) in ('bx', 'ax')
                              and k.op2 and k.op2.type == OpType.IMM8 and k.op2.disp == 1
                              for k in window[wi + 1:])
                bound = j.op2.disp + 1 if doubled else j.op2.disp // 2 + 1
            elif j.mnemonic == 'mov' and reg == 'bx':
                bx_imm = j.op2.disp
            elif j.mnemonic == 'mov' and reg == 'cx':
                cx_imm = j.op2.disp
        got = arms_at(cs * 16, ins, o, bx_imm, cx_imm, bound)
        if got:
            out[ins.address] = got[0]
            tmap[ins.address] = got[1]
            bases[ins.address] = cs * 16
            if got[2]:
                unb.add(ins.address)
            continue
        if not infer or io is None:
            continue
        strict, loose = {}, {}
        lo_b = max(0, (io - 0xFFF0) & ~0xF)
        for base in range(lo_b, io + 1, 16):
            got = arms_at(base, ins, o, bx_imm, cx_imm, bound)
            if not got:
                continue
            # Borland lays the table (or the sparse value list) right after the
            # jmp. Without this the wrong bases pass: a list of small values
            # plus almost any base lands inside the function.
            if 0 <= got[1][0] - (ins.offset + ins.length) <= 8:
                strict[base] = got
            # Fallback for a table parked elsewhere in the function: dense
            # switches only (no sparse value list); an unbounded one needs a
            # 4+ run to count.
            elif cx_imm is None and lo <= got[1][0] < hi and (bound or len(got[0]) >= 4):
                loose[base] = got
        found = strict if strict else loose
        if os.environ.get('TGX_DEBUG_INFER'):
            print(f'  INFER fn@{io:X} jmp@{ins.address:X}: bound={bound} cx={cx_imm} '
                  f'strict={[hex(b) for b in strict]} loose={[hex(b) for b in loose]}')
        pending.append((ins, found))
    sets = [set(f) for _, f in pending if f]
    if sets:
        common = set.intersection(*sets)
        if len(common) == 1:
            base, = common
            for ins_, f in pending:
                if base in f:
                    out[ins_.address] = f[base][0]
                    tmap[ins_.address] = f[base][1]
                    bases[ins_.address] = base
                    if f[base][2]:
                        unb.add(ins_.address)
            inferred.append(base >> 4)
    # Unbounded table: some entries may be tail jumps to other functions (outside
    # [lo, hi)), so the strict run above can stop early. Nothing can point into
    # the table itself, so the table ends at the first arm target that lies
    # after its start. If a run of entries ends exactly there (<= 128 entries),
    # that is the real table; otherwise keep the strict run (a longer run would
    # just be junk words that happen to land in range).
    for addr in list(unb):
        base = bases[addr]
        first, _ = tmap[addr]
        arms, limit, k = [], None, 0
        while k < 128:
            pos = first + 2 * k
            if limit is not None and pos >= limit:
                break
            a = pos + hdr
            if a + 2 > len(data):
                limit = None
                break
            t = base + int.from_bytes(data[a:a + 2], 'little')
            if not (base <= t < hi):
                limit = None
                break
            arms.append(t)
            if t >= first + 2:
                limit = t if limit is None else min(limit, t)
            k += 1
        else:
            limit = None
        if limit is not None and len(arms) >= len(out[addr]):
            out[addr] = arms
            tmap[addr] = (first, first + 2 * len(arms))
    # Unbounded tables run into the next table; cut each where the next starts.
    starts = sorted({t[0] for t in tmap.values()})
    for addr in list(unb):
        first, end = tmap[addr]
        nxt = next((x for x in starts if x > first), None)
        if nxt is not None and end > nxt:
            n = (nxt - first) // 2
            out[addr] = out[addr][:n]
            tmap[addr] = (first, first + 2 * n)
            if n < 3:
                del out[addr], tmap[addr]
                unb.discard(addr)
    return out, inferred, tmap, unb, bases


# Functions skipped by the lifter and supplied natively by the runtime
# (same fn_XXXXX name, so callers and the dispatch table are unchanged).
# Runtime hooks called at the entry of a lifted function (after its prologue).
ENTRY_HOOKS = {}

# Guest speed: count the original instructions. Each loop back-edge adds its body's
# instruction count (RECOMP_TICKN); each function entry adds the function's length.
_orig_lift_function = Lifter.lift_function
_NONCMP_STRING = ('movsb', 'movsw', 'movsd', 'stosb', 'stosw', 'stosd', 'lodsb', 'lodsw', 'lodsd',
                  'outsb', 'outsw', 'insb', 'insw')
def _lift_function_counting(self, name, insns, *a, **k):
    # F2 (REPNZ) on a non-comparing string op repeats exactly like F3 (REP): the CPU
    # ignores ZF there. TGX.EXE's planar blitter (fn_1DA1A, `repnz movsb`) relies on
    # it; lift16 only repeats repnz for scas/cmps, so it copied one byte per row.
    for x in insns:
        if getattr(x, 'prefix', '') == 'repnz' and x.mnemonic in _NONCMP_STRING:
            x.prefix = 'rep'
    self._cur_insns = insns
    body = _orig_lift_function(self, name, insns, *a, **k)
    return body.replace("(CPU *cpu)\n{", f"(CPU *cpu)\n{{\n    RECOMP_COUNT({len(insns)});", 1)
def _tick_back_edge_counting(self, inst, target):
    if target <= inst.address:
        n = sum(1 for x in getattr(self, "_cur_insns", ()) if target <= x.address <= inst.address) or 1
        self._emit(f"RECOMP_TICKN(cpu, {n});")
Lifter.lift_function = _lift_function_counting
Lifter._tick_back_edge = _tick_back_edge_counting

OVERRIDES = {
    # none: TGX.EXE has no 8087 emulator (no CD 34..3D sites)
}


class X87Lifter(Lifter):
    """lift16's x87 table plus the opcodes ON.EXE uses that it lacks."""
    def _lift_x87(self, inst):
        if inst.fpu[0] == 0xDF and len(inst.fpu) >= 2 and (inst.fpu[1] >> 6) != 3 \
                and ((inst.fpu[1] >> 3) & 7) in (4, 6):        # fbld / fbstp
            seg, off = lift16._mem_addr(inst.op1)
            at = f'cpu, {seg}, {off}'
            if ((inst.fpu[1] >> 3) & 7) == 4:
                return f'x87_push(x87_bcd_rd({at}));'
            return f'x87_bcd_wr({at}, X87_ST(0)); x87_pop();'
        if inst.fpu[0] == 0xD9 and len(inst.fpu) == 2:
            if inst.fpu[1] == 0xE5:
                return 'x87_fxam();'
            if inst.fpu[1] == 0xF9:                    # fyl2xp1
                return 'X87_ST(1) = X87_ST(1) * log2(X87_ST(0) + 1.0); x87_pop();'
        return super()._lift_x87(inst)


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_EXE
    data = open(exe, "rb").read()

    a = analyze.Analyzer(data)
    a.find_overlays()
    a.detect_all_functions()
    HDR = a.hdr_size
    fs, code_end = lm.real_functions(a)
    # Borland startup begins `mov dx, DGROUP`; code runs right up to DGROUP.
    # largemodel16's heuristic stops early in TGX.EXE (0x2A822, inside the last
    # code modules), so the far calls into 2A66:/2AC4: were dropped.
    if data[HDR] == 0xBA:
        dg_img = int.from_bytes(data[HDR + 1:HDR + 3], "little") * 16
        if code_end - HDR < dg_img:
            code_end = dg_img + HDR
    print(f"{os.path.basename(exe)}: hdr 0x{HDR:X}, code ends at image "
          f"0x{code_end - HDR:X}, {len(fs)} functions")

    det_end = {f.start - HDR: f.end - HDR for f in fs}
    starts = set(det_end)
    first_det = min(starts)

    # Borland c0 startup: image 0 .. first detected function.
    call_tgts = set()
    try:
        for ins in Decoder(data[HDR:first_det + HDR], base_offset=0).decode_all():
            if ins.mnemonic == "call" and ins.op1 and ins.op1.type == OpType.REL16:
                t = ins.op1.disp & 0xFFFF
                if 0 < t < first_det:
                    call_tgts.add(t)
    except Exception:
        pass

    # Turbo C 2.0 startup hooks: `push cs / call word ds:[vec]` where the
    # vector (_cleanup / _checknull / _restorezero) is a near pointer into the
    # startup segment, initialised in DGROUP. No TC++-style _INIT_ table exists
    # in ON.EXE; these vectors are its only data-referenced code pointers.
    n_vec = 0
    vec_tgts = set()
    try:
        sb = data[HDR:HDR + first_det]
        k = sb.find(b"\xba")                    # first `mov dx, DGROUP`
        dg = int.from_bytes(sb[k + 1:k + 3], "little") * 16
        for ins in Decoder(sb, base_offset=0).decode_all():
            o = ins.op1
            if (ins.mnemonic == "call" and o and o.type == OpType.MEM
                    and not o.base and not getattr(o, "index", None) and o.size == 2):
                a_ = dg + o.disp + HDR
                t = int.from_bytes(data[a_:a_ + 2], "little")
                if 0 < t < first_det:
                    call_tgts.add(t)
                    n_vec += 1
                elif first_det <= t < code_end - HDR:
                    vec_tgts.add(t)         # inside an analyzer range: force a start
    except Exception:
        pass

    funcs = [("fn_00000", 0, first_det)]
    ct = sorted(call_tgts)
    for i, s in enumerate(ct):
        funcs.append((f"fn_{s:05X}", s, ct[i + 1] if i + 1 < len(ct) else first_det))
    for s in sorted(starts):
        funcs.append((f"fn_{s:05X}", s, det_end[s]))
    seen = {}
    for name, s, e in funcs:
        if s not in seen or s in det_end:
            seen[s] = (name, s, det_end.get(s, e))
    funcs = sorted(seen.values(), key=lambda t: t[1])
    known = {io: name for name, io, _ in funcs}
    print(f"  startup: fn_00000=[0,0x{first_det:X}) + {len(ct)} call-target subroutines "
          f"({n_vec} via startup hook vectors)")

    def decode(s):
        try:
            return Decoder(data[s + HDR:det_end.get(s, s) + HDR], base_offset=s).decode_all()
        except Exception:
            return []
    cs_of = build_segmap(det_end, decode, code_end - HDR)

    code_end_img = code_end - HDR

    def flow_end(t, cap):
        """End of a forced function: follow control flow to the first ret/retf
        that no earlier jump reaches past (next start is the usual answer)."""
        try:
            insns = Decoder(data[t + HDR:cap + HDR], base_offset=t).decode_all()
        except Exception:
            return None
        reach = t
        for ins in insns:
            o = ins.op1
            if (ins.mnemonic.startswith(('j', 'loop')) and o
                    and o.type in (OpType.REL8, OpType.REL16)):
                reach = max(reach, t + (o.disp & 0xFFFF))
            if ins.mnemonic in ('ret', 'ret far', 'retf') and ins.offset >= reach:
                return ins.offset + ins.length
        return None

    def decode_func(io, end, cs, infer=False):
        """Decode a function around its switch tables.

        Linear decode first to find the tables, then decode again skipping the
        table bytes so the arms land on real instruction boundaries. A bounded
        switch with an arm off a boundary is dropped (it dispatches at
        runtime); an unbounded one keeps its leading arms that are on
        boundaries (its length was a guess) and the function is decoded again
        with the shortened table.
        """
        def piecewise(tabs):
            cuts, pos = [], io
            for ts, te in sorted(tabs):
                ts, te = max(ts, pos), min(te, end)
                if ts >= te:
                    continue
                cuts.append((pos, ts))
                pos = te
            cuts.append((pos, end))
            insns = []
            for a_, b_ in cuts:
                if b_ > a_:
                    piece = Decoder(data[a_ + HDR:b_ + HDR], base_offset=a_).decode_all()
                    # The decoder's `address` and relative-branch `disp` are
                    # relative to the buffer it was given, not to base_offset.
                    # Re-express both against the function start so every piece
                    # agrees with the first one.
                    shift = a_ - io
                    for x in piece:
                        x.address = x.offset - io
                        o = x.op1
                        if shift and o and o.type in (OpType.REL8, OpType.REL16):
                            o.disp += shift
                    insns += piece
            return insns

        insns = Decoder(data[io + HDR:end + HDR], base_offset=io).decode_all()
        jt, inf, tmap, unb, bases = jump_tables(data, HDR, insns, cs, io, end, io=io, infer=infer)
        if tmap:
            for _ in range(2):
                insns = piecewise(set(tmap.values()))
                offs = {x.offset for x in insns}
                changed = False
                for addr in list(jt):
                    arms = jt[addr]
                    if addr in unb:
                        # arms outside this function are tail jumps (runtime
                        # dispatch); only internal arms can be gotos, and an
                        # internal arm off an instruction boundary is dropped.
                        keep = [t for t in arms if not (io <= t < end) or t in offs]
                        n = sum(1 for t in keep if io <= t < end)
                        if len(keep) < len(arms):
                            jt[addr] = keep
                            changed = True
                        arms = keep
                        if n < 1:
                            if os.environ.get('TGX_DEBUG_SWITCH'):
                                print(f"  DROP fn@{io:X} jmp@{addr:X} unbounded arms="
                                      f"{[hex(t) for t in arms[:8]]} on-boundary prefix={n}")
                            del jt[addr], tmap[addr]
                            changed = True
                    elif not all(t in offs for t in arms):
                        del jt[addr], tmap[addr]
                        changed = True
                if not changed:
                    break
            else:
                insns = piecewise(set(tmap.values()))
        return insns, jt, inf, bases

    # Segment inference from switch tables: where the segment map guessed wrong
    # the table reads junk; a base that makes every arm land on an instruction
    # boundary is the real CS. Applied before lifting so wrap fixing, SEG_xxxx
    # and `push cs` all see it.
    cs_over, cs_conflict = {}, 0
    for name, io, end in funcs:
        try:
            _, _, inf, _b = decode_func(io, end, cs_of(io), infer=True)
        except Exception:
            continue
        if inf:
            if len(set(inf)) > 1:
                cs_conflict += 1
                continue
            cs_over[io] = inf[0]
    def propagate_cs():
        """A function nested in one whose CS a switch table gave inherits it
        (forced starts overlap the analyzer's function and share its module)."""
        ends_by_start = {io: end for _, io, end in funcs}
        for io, cs in list(cs_over.items()):
            if io not in ends_by_start:
                continue
            for _, io2, _e in funcs:
                if io2 != io and io <= io2 < ends_by_start[io] and io2 not in cs_over \
                        and 0 <= io2 - cs * 16 < 0x10000:
                    cs_over[io2] = cs

    propagate_cs()
    if cs_over:
        print(f"  segment overrides from switch tables: {len(cs_over)} functions "
              f"({cs_conflict} ambiguous, skipped)")
    _cs_of = cs_of
    cs_of = lambda fn: cs_over.get(fn, _cs_of(fn))

    def lift_pass(funcs, known):
        os.makedirs(OUT, exist_ok=True)
        res = dict(bodies=[], calls=set(), lifted=0, failed=[], wrapped=0, segs=set(),
                   switches=0, arms=0, switch_total=0, tail=set(), thunks=set(),
                   tables={}, unres=[], overridden=[])
        for name, io, end in funcs:
            cs = cs_of(io)
            res["segs"].add(cs)
            if io in OVERRIDES:
                res["overridden"].append(name)
                continue
            try:
                insns, jt, _, jbases = decode_func(io, end, cs, infer=True)
                base = cs * 16
                for ins in insns:             # wrap-correct near call/jmp targets
                    o = ins.op1
                    if (o and o.type in (OpType.REL8, OpType.REL16)
                            and (ins.mnemonic in ("call", "jmp", "jcxz")
                                 or ins.mnemonic.startswith("loop")
                                 or (ins.mnemonic[0] == "j" and ins.mnemonic != "jmp"))):
                        # The decoder masks a backward branch below the function
                        # start to 16 bits (0xFFD7); undo that for every relative
                        # branch kind, not only call/jmp rel16 -- else a backward
                        # `loop`/`jcc` out of a split function lands 0x10000 high.
                        t = base + ((io - base + o.disp) & 0xFFFF)
                        if t != io + o.disp:
                            o.disp = t - io
                            res["wrapped"] += 1
                # Near `jmp` out of the function is a tail call. The lifter emits
                # it as recomp_dispatch without naming the target, so the
                # forced-start search never sees it unless collected here.
                for ins in insns:
                    o = ins.op1
                    if ((ins.mnemonic == 'jmp' and o and o.type == OpType.REL16)
                            or (ins.mnemonic[0] == 'j' and ins.mnemonic != 'jmp'
                                and o and o.type in (OpType.REL8, OpType.REL16))
                            or (ins.mnemonic.startswith('loop') and o and o.type == OpType.REL8)):
                        t = io + o.disp
                        if not (io <= t < end) and 0 <= t < code_end_img:
                            res["tail"].add(t)
                lifter = X87Lifter(hdr_size=HDR, known_funcs=known)
                lifter.x87 = True          # real x87 ops (needs x87_* in the runtime)
                lifter.dispatch = True
                lifter.far_base = 0
                lifter.jump_tables = jt
                # Video-mode thunk: `xor bh,bh / mov bl,[mode] / shl bx,1 /
                # jmp cs:[bx+table]` -- each driver entry point picks its
                # per-mode routine from a table of near offsets.
                for k, x in enumerate(insns):
                    o = x.op1
                    if (x.mnemonic == 'jmp' and o and o.type == OpType.MEM
                            and o.base == 'bx' and o.seg == 'cs' and x.address not in jt
                            and k == 3):    # the thunk is the whole function (starts at the xor)
                        a3, a2, a1 = insns[k - 3], insns[k - 2], insns[k - 1]
                        if (a3.mnemonic == 'xor' and repr(a3.op1) == 'bh' == repr(a3.op2)
                                and a2.mnemonic == 'mov' and repr(a2.op1) == 'bl'
                                and a2.op2 and a2.op2.type == OpType.MEM
                                and a1.mnemonic == 'shl' and repr(a1.op1) == 'bx'):
                            res["thunks"].add((cs, o.disp))
                # Tables validated here, so another function reading the same
                # (CS base, disp) can reuse them; and the switches that failed.
                by_addr = {x.address: x for x in insns}
                for addr, arms in jt.items():
                    d = by_addr[addr].op1.disp
                    res["tables"].setdefault(d, {})[jbases[addr]] = arms
                for x in insns:
                    o = x.op1
                    if (x.mnemonic == 'jmp' and o and o.type == OpType.MEM
                            and o.base == 'bx' and o.seg == 'cs' and x.address not in jt):
                        res["unres"].append((io, end, cs, o.disp))
                res["switches"] += len(jt)
                res["arms"] += sum(len(v) for v in jt.values())
                if os.environ.get("TGX_DEBUG_SWITCH"):
                    for k, x in enumerate(insns):
                        o = x.op1
                        if (x.mnemonic == 'jmp' and o and o.type == OpType.MEM
                                and o.base == 'bx' and o.seg == 'cs'
                                and x.address not in jt):
                            t = cs * 16 + o.disp + HDR
                            words = [int.from_bytes(data[t + q * 2:t + q * 2 + 2], 'little')
                                     for q in range(8)]
                            print(f"  UNRESOLVED {name} cs={cs:04X} jmp@{x.address:X} "
                                  f"disp={o.disp:#x} fn=[{io:X},{end:X}) "
                                  f"prev={[ (q.mnemonic, str(q.op1), str(q.op2)) for q in insns[max(0,k-4):k]]} "
                                  f"words={[hex(w) for w in words]}")
                res["switch_total"] += sum(
                    1 for x in insns if x.mnemonic == 'jmp' and x.op1
                    and x.op1.type == OpType.MEM and x.op1.base == 'bx'
                    and x.op1.seg == 'cs')
                lift16._CODE_SEG = f"{cs:04X}"
                body = lifter.lift_function(name, insns, io, is_far=True)
                body = body.replace("(CPU *cpu)\n{",
                                    f"(CPU *cpu)\n{{\n    cpu->cs = SEG_{cs:04X};", 1)
                if io in ENTRY_HOOKS:
                    body = body.replace(f'RECOMP_ENTER("{name}");',
                                        f'RECOMP_ENTER("{name}");\n    {ENTRY_HOOKS[io]}(cpu);', 1)
                res["bodies"].append(body)
                res["calls"] |= lifter.func_calls
                res["lifted"] += 1
            except Exception as e:
                res["failed"].append((name, str(e)))
                res["bodies"].append(f"/* {name}: lift failed: {e} */\n"
                                     f"void {name}(CPU*cpu){{(void)cpu;}}")
        return res

    # Iterate: unresolved far calls whose target is real code become forced
    # function starts (assembly helpers have no prologue, so the analyzer
    # misses them). Far targets past the code region are data noise: ignored.
    forced_total, ignored, dbg_seen = 0, set(), set()
    # Dispatch-miss feedback: addresses the runtime failed to dispatch (written
    # by sso to work/tgx_misses.txt) are real code the static pass never named.
    miss_file = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                             "work", "tgx_misses.txt")
    fed = set()
    # Only the curated, committed list is fed back. The runtime writes what it finds to
    # work/tgx_misses_new.txt instead: a crash calls into the middle of code, and taking such an
    # address as a function start splits that function. That happened -- the Day Dock heap
    # overflow recorded 12E21h, inside Shape Station's overlap check fn_12D5A, and the next lift
    # cut that loop apart. New entries are reviewed and moved over by hand (tools/converge.sh
    # merges them automatically for development runs).
    if os.path.exists(miss_file):
        for ln in open(miss_file):
            ln = ln.strip()
            if ln:
                t = int(ln, 16)
                if 0 < t < code_end_img and t not in known:
                    fed.add(t)
        print(f"  dispatch-miss feedback: {len(fed)} runtime-discovered starts from {os.path.basename(miss_file)}")
    newf = os.path.join(os.path.dirname(miss_file), "tgx_misses_new.txt")
    if os.path.exists(newf):
        new_ = {ln.strip() for ln in open(newf) if ln.strip()} - {ln.strip() for ln in open(miss_file) if ln.strip()} if os.path.exists(miss_file) else set()
        if new_:
            print(f"  NOTE: work/tgx_misses_new.txt has {len(new_)} unreviewed address(es) the runtime could not dispatch "
                  f"({' '.join(sorted(new_)[:8])}); not used. Send it to the maintainer, or for development run tools/converge.sh.")
    for rnd in range(6):
        propagate_cs()
        res = lift_pass(funcs, known)
        new = set()
        for c in res["calls"]:
            if c in known.values():
                continue
            if c.startswith("far_"):
                _, sg, off = c.split("_")
                t = int(sg, 16) * 16 + int(off, 16)
            elif c.startswith("res_"):        # near target the analyzer missed
                t = int(c[4:], 16)
            else:
                continue
            if 0 <= t < code_end_img:
                if t not in known:
                    new.add(t)
            else:
                ignored.add(c)
        for t in res["tail"]:
            if t not in known:
                new.add(t)
        for t in vec_tgts:
            if t not in known:
                new.add(t)
        for t in fed:
            if t not in known:
                new.add(t)
        # Video-mode thunks: tables of one word per mode (0 = unsupported),
        # laid out back to back. A thunk's table ends where the next thunk's
        # (same CS) begins; the last one gets the typical length.
        by_cs = {}
        for cs_, d in res["thunks"]:
            by_cs.setdefault(cs_, set()).add(d)
        n_thunk_arms = 0
        for cs_, ds in by_cs.items():
            ds = sorted(ds)
            gaps = [(b - a) // 2 for a, b in zip(ds, ds[1:]) if 0 < (b - a) // 2 <= 16]
            typical = max(set(gaps), key=gaps.count) if gaps else 5
            for k, d in enumerate(ds):
                n = (ds[k + 1] - d) // 2 if k + 1 < len(ds) and (ds[k + 1] - d) // 2 <= 16 else typical
                for q in range(n):
                    a = cs_ * 16 + d + 2 * q + HDR
                    w = int.from_bytes(data[a:a + 2], 'little')
                    t = cs_ * 16 + w
                    if os.environ.get("TGX_DEBUG_SWITCH") and (cs_, d, q) not in dbg_seen and w:
                        dbg_seen.add((cs_, d, q))
                        print(f"  THUNK cs={cs_:04X} table disp={d:#x} entry {q}: -> {t:05X}")
                    if w and 0 <= t < code_end_img:
                        n_thunk_arms += 1
                        if t not in known:
                            new.add(t)
        thunk_stats = (len(res["thunks"]), n_thunk_arms)
        # Shared tables: a function that jumps through a table another function
        # already resolved (same CS base and disp -- e.g. a copy of a blitter in
        # the same module) gets its arms as forced starts. If its CS was
        # guessed wrong but exactly one validated base fits, adopt that CS.
        cs_changed, n_shared = False, 0
        for io_, end_, cs_, d in res["unres"]:
            cands = res["tables"].get(d, {})
            base = cs_ * 16
            if base not in cands:
                fit = [b for b in cands if 0 <= io_ - b < 0x10000]
                if len(fit) != 1:
                    continue
                base = fit[0]
                if cs_over.get(io_) != base >> 4:
                    cs_over[io_] = base >> 4
                    cs_changed = True
            for t in cands[base]:
                if 0 <= t < code_end_img:
                    n_shared += 1
                    if t not in known:
                        new.add(t)
        shared_stats = n_shared
        if not new and not cs_changed:
            break
        allpts = sorted(set(known) | new)
        for t in sorted(new):
            i = allpts.index(t)
            e = allpts[i + 1] if i + 1 < len(allpts) else None
            e = e or flow_end(t, min(code_end_img, t + 0x400)) or t + 0x40
            funcs.append((f"fn_{t:05X}", t, e))
            known[t] = f"fn_{t:05X}"
        funcs.sort(key=lambda x: x[1])
        forced_total += len(new)
        print(f"  round {rnd + 1}: {len(new)} forced function starts (far + near)")
    bodies, all_calls, lifted = res["bodies"], res["calls"], res["lifted"]
    failed, n_wrapped, segs_used = res["failed"], res["wrapped"], res["segs"]
    print(f"  switches: {res['switches']} resolved of {res['switch_total']} "
          f"`jmp cs:[bx+..]` ({res['arms']} arms)")
    print(f"  shared-table switches: {shared_stats} arms reused from tables resolved elsewhere")
    print(f"  video-mode thunks: {thunk_stats[0]} tables, {thunk_stats[1]} per-mode arms")
    print(f"  native overrides: {', '.join(res['overridden']) or 'none'}")
    print(f"  forced starts total: {forced_total}; ignored out-of-code far targets: {len(ignored)}")

    names = [n for n, _, _ in funcs]
    stubs = sorted(c for c in all_calls if c not in set(names))
    import zlib
    with open(os.path.join(OUT, "image_id.h"), "w") as f:
        f.write("/* identity of the load module this lift came from (checked at load time) */\n"
                f"#define TGX_IMAGE_CRC32 0x{zlib.crc32(data[HDR:]) & 0xFFFFFFFF:08X}u\n"
                f"#define TGX_IMAGE_SIZE {len(data) - HDR}u\n")
    for old in os.listdir(OUT):
        if old.startswith("recomp_") and old.endswith((".c", ".h")):
            os.remove(os.path.join(OUT, old))
    for i in range(0, len(bodies), CHUNK):
        with open(os.path.join(OUT, f"recomp_{i // CHUNK:03d}.c"), "w") as f:
            f.write('#include "recomp_all.h"\n\n' + "\n\n".join(bodies[i:i + CHUNK]) + "\n")
    with open(os.path.join(OUT, "recomp_all.h"), "w") as f:
        f.write("#ifndef RECOMP_ALL_H\n#define RECOMP_ALL_H\n")
        f.write('#include "cpu.h"\n#include "runtime16.h"\n#include "x87.h"\n\n')
        for sg in sorted(segs_used):
            f.write(f"#define SEG_{sg:04X} 0x{sg:04X}\n")
        f.write("\n")
        for n in names:
            f.write(f"void {n}(CPU *cpu);\n")
        for st in stubs:                      # unresolved-call stubs (defined in recomp_dispatch.c)
            f.write(f"void {st}(CPU *cpu);\n")
        f.write("\n/* native overrides (implement in the runtime):\n")
        for io_, why in sorted(OVERRIDES.items()):
            f.write(f" *   fn_{io_:05X}: {why}\n")
        f.write(" */\n")
        f.write("\n#endif\n")

    # Dispatch table (indirect call/jmp by address) and stubs for call targets
    # that resolved to nothing. Image-space linear address = seg*16 + off.
    live = sorted((io, n) for n, io, _ in funcs)
    for old in ("vga_dispatch.c", "vga_000.c", "tmpl_000.c"):          # outputs of older lifter versions
        if os.path.exists(os.path.join(OUT, old)):
            os.remove(os.path.join(OUT, old))
    with open(os.path.join(OUT, "recomp_dispatch.c"), "w") as f:
        f.write('#include "recomp_all.h"\n#include "portable.h"\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n\n')
        f.write("typedef void (*recomp_fn)(CPU *);\n")
        f.write("typedef struct { unsigned addr; recomp_fn fn; } DispEntry;\n")
        f.write(f"static const DispEntry g_disp[{len(live)}] = {{\n")
        for io_, n in live:
            f.write(f"  {{0x{io_:05X}, {n}}},\n")
        f.write("};\n")
        f.write(f"#define N_DISP {len(live)}\n#define CODE_END 0x{code_end_img:05X}u   /* misses past here are data, not code */\n")
        f.write("""
/* in-range misses are recorded for the next lift round (dispatch feedback) */
#define MAXMISS 4096
static unsigned g_miss[MAXMISS]; static int g_nmiss;
static int g_trace = -1;
static void note_miss(unsigned addr) {
    for (int i = 0; i < g_nmiss; i++) if (g_miss[i] == addr) return;
    if (g_nmiss < MAXMISS) g_miss[g_nmiss++] = addr;
}
/* merge this run's misses into path (work/tgx_misses.txt) */
void recomp_dump_misses(const char *path) {
    if (!g_nmiss) return;                    /* nothing new: leave no file behind */
    FILE *r = fopen(path, "r");
    if (r) { unsigned a; while (fscanf(r, "%x", &a) == 1) note_miss(a); fclose(r); }
    FILE *w = fopen(path, "w"); if (!w) return;
    for (int i = 0; i < g_nmiss; i++) fprintf(w, "%05X\\n", g_miss[i]);
    fclose(w);
}
/* 1 = dispatched, 0 = no function at that address */
void recomp_miss_report(CPU *cpu, unsigned seg, unsigned off);
int recomp_dispatch(CPU *cpu, unsigned seg, unsigned off) {
    unsigned addr = ((seg << 4) + off) & 0xFFFFF;
    int lo = 0, hi = N_DISP - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_disp[mid].addr == addr) { g_disp[mid].fn(cpu); return 1; }
        if (g_disp[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    if (g_trace < 0) g_trace = getenv("TGX_TRACE") != NULL;
    recomp_miss_report(cpu, seg, off);
    if (addr && off < 0xFF00 && addr < CODE_END) note_miss(addr);   /* offsets near 0xFFFF are negative-wrapped garbage */
    if (g_trace) {
        fprintf(stderr, "[disp] MISS %04X:%04X (image %05X) ds=%04X; from:\\n", seg, off, addr, cpu->ds);
        void *bt[6]; int n = backtrace(bt, 6); backtrace_symbols_fd(bt + 1, n - 1, 2);
    }
    return 0;
}
/* A miss must drop the return frame the call site pushed. */
void dispatch_near(CPU *cpu, unsigned seg, unsigned off) { if (!recomp_dispatch(cpu, seg, off)) cpu->sp += 2; }
void tgx_xms(CPU *cpu);
void dispatch_far(CPU *cpu, unsigned seg, unsigned off)  { if (seg == 0xF000 && off == 0xFF60) { tgx_xms(cpu); cpu->sp += 4; return; } /* XMS driver entry */ if (seg == 0xF000 && off == 0xFF53) { cpu->sp += 6; return; } /* BIOS ROM iret: pops ip,cs,flags */ if (!recomp_dispatch(cpu, seg, off)) cpu->sp += 4; }
""")
        f.write("\n/* call targets the lift could not resolve: log, drop the frame */\n")
        for st in stubs:
            drop = 4 if st.startswith("far_") else 2
            f.write(f'void {st}(CPU *cpu) {{ static int n; if (n++ < 4) fprintf(stderr, "[stub] {st}\\n"); cpu->sp += {drop}; }}\n')

    print(f"\nlifted {lifted}/{len(funcs)} functions, {len(failed)} lift errors, "
          f"{n_wrapped} wrapped near targets, {len(stubs)} unresolved call targets")
    if stubs:
        print("  unresolved call targets (first 12): " + ", ".join(stubs[:12]))
    for n, e in failed[:20]:
        print(f"  FAILED {n}: {e}")
    print(f"output: {OUT}  ({(len(bodies) + CHUNK - 1) // CHUNK} chunks)")


if __name__ == "__main__":
    main()
