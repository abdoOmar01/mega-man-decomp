"""Recursive-descent disassembler / control-flow analyzer for Mega Man (UxROM).

Locations are (bank, addr): bank 7 for $C000-$FFFF, 0-6 for $8000-$BFFF.

Analysis
--------
* Entries (function starts) come from vectors, JSR targets, jump tables,
  config hints, runtime coverage, cross-region transfers and TXS resume points.
* A function body is everything reachable from its entry through fallthrough,
  branches and JMP abs, without crossing into another entry or into the other
  ROM region (fixed <-> banked).
* Which bank is mapped at $8000 is tracked by constant propagation (A/X/Y
  constants, writes to the bus-conflict table at $C000-$C007) and per-function
  summaries ("keeps bank" / "sets bank n"), so calls from the fixed bank into
  $8000-$BFFF resolve to a bank.
* Code shared by several bodies is split off into its own entry, so in the end
  every instruction belongs to exactly one function.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from m6502 import Insn, OPS, MODE_LEN, BRANCHES  # noqa: E402
from rom import Rom, ROOT  # noqa: E402
from symbols import Symbols  # noqa: E402

try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None

FIXED = 7
UNSET = "unset"     # lattice bottom for bank entry state
ENTRY = "entry"     # symbolic: bank unchanged since function entry


def parse_loc(s):
    b, a = s.split(":")
    return (int(b), int(a, 16))


def fmt_loc(loc):
    return "%d:%04X" % loc


def region(addr):
    """0: switchable, 1: fixed, None: not ROM."""
    return (addr >> 14) & 1 if addr >= 0x8000 else None


def region_bank(bank_ctx, addr):
    """Bank of a code address given the bank mapped at $8000 (None = unknown)."""
    if addr >= 0xC000:
        return FIXED
    if addr >= 0x8000:
        return bank_ctx
    return None


def load_config(path=None):
    path = path or os.path.join(ROOT, "config", "megaman.yaml")
    with open(path) as f:
        cfg = yaml.safe_load(f) or {}
    for k in ("entries", "coverage", "jump_tables", "data"):
        cfg[k] = cfg.get(k) or []
    cfg["names"] = cfg.get("names") or {}
    return cfg


def load_coverage(paths):
    entries, executed = set(), set()
    for p in paths:
        p = p if os.path.isabs(p) else os.path.join(ROOT, p)
        if not os.path.exists(p):
            continue
        for line in open(p):
            parts = line.split()
            if len(parts) != 3:
                continue
            loc = (int(parts[1]), int(parts[2], 16))
            (entries if parts[0] == "E" else executed).add(loc)
    return entries, executed


def join(a, b):
    if a == UNSET:
        return b
    if b == UNSET:
        return a
    return a if a == b else None


class State:
    """Abstract state for the bank-tracking dataflow."""
    __slots__ = ("a", "x", "y", "bank", "srca", "zp", "stack")

    def __init__(self, bank):
        self.a = self.x = self.y = None
        self.bank = bank
        self.srca = None    # ('tbl', base, idxreg) if A came from a table
        self.zp = {}        # zp addr -> src
        self.stack = ()     # abstract pushes (srcs)

    def copy(self):
        s = State(self.bank)
        s.a, s.x, s.y, s.srca = self.a, self.x, self.y, self.srca
        s.zp = dict(self.zp)
        s.stack = self.stack
        return s

    def key(self):
        return (self.a, self.x, self.y, self.bank, self.srca,
                tuple(sorted(self.zp.items())), self.stack)

    def join(self, o):
        s = State(self.bank if self.bank == o.bank else None)
        s.a = self.a if self.a == o.a else None
        s.x = self.x if self.x == o.x else None
        s.y = self.y if self.y == o.y else None
        s.srca = self.srca if self.srca == o.srca else None
        s.zp = {k: v for k, v in self.zp.items() if o.zp.get(k) == v}
        s.stack = self.stack if self.stack == o.stack else ()
        return s


class Function:
    def __init__(self, loc):
        self.loc = loc
        self.body = []          # sorted list of instruction addresses
        self.entry_bank = UNSET  # only meaningful for fixed-bank functions
        self.summary = UNSET     # 'keep' | ('set', n) | None(top)
        self.calls = []          # (site_addr, callee_loc or None, target)
        self.exits = []          # (site_addr, kind, target_loc)
        self.unresolved = []     # (site_addr, text)


class Analyzer:
    def __init__(self, rom=None, cfg=None):
        self.rom = rom or Rom()
        self.cfg = cfg or load_config()
        self.cov_entries, self.cov_exec = load_coverage(self.cfg["coverage"])
        self.icache = {}
        self.entries = {}       # loc -> reason
        self.funcs = {}
        self.tables = []        # discovered jump tables (for the listing)
        self.names = {parse_loc(k): v for k, v in self.cfg["names"].items()}
        # routines called as `JSR routine` followed by an inline table of code
        # pointers (they pop the return address and JMP through the table)
        self.inline_args = self.inline_lists = {}       # (recomp.py knows more kinds of games)
        self.inline_table_fns = {parse_loc(x) for x in self.cfg.get("inline_table_routines") or []}

    # ---------- decoding ----------
    def byte(self, bank, addr):
        b = region_bank(bank, addr)
        return self.rom.byte(b, addr)

    def decode(self, loc):
        if loc in self.icache:
            return self.icache[loc]
        bank, addr = loc
        try:
            data = bytes(self.byte(bank, (addr + i) & 0xFFFF) if addr + i <= 0xFFFF else 0
                         for i in range(3))
            ins = Insn(addr, data)
            # do not let an instruction straddle the banked/fixed boundary
            if addr < 0xC000 <= addr + ins.size - 1:
                ins = None
        except ValueError:
            ins = None
        self.icache[loc] = ins
        return ins

    def valid_code(self, loc, n=4):
        """Heuristic: n instructions decode cleanly (or end in a terminator)."""
        bank, addr = loc
        if addr < 0x8000 or bank is None:
            return False
        for _ in range(n):
            ins = self.decode((bank, addr))
            if ins is None or ins.mn == "BRK":
                return False
            if ins.mn in ("RTS", "RTI", "JMP"):
                return True
            addr += ins.size
            if addr > 0xFFFF:
                return False
        return True

    # ---------- entries ----------
    def add_entry(self, loc, reason):
        if loc[0] is None or loc[1] < 0x8000:
            return False
        if self.decode(loc) is None:
            return False
        if loc not in self.entries:
            self.entries[loc] = reason
            self.funcs[loc] = Function(loc)
            return True
        return False

    def seed(self):
        v = self.rom.vectors()
        self.add_entry((FIXED, v["reset"]), "reset")
        self.add_entry((FIXED, v["nmi"]), "nmi")
        self.add_entry((FIXED, v["irq"]), "irq")
        for e in self.cfg["entries"]:
            self.add_entry(parse_loc(e), "config")
        for loc in self.cov_entries:
            self.add_entry(loc, "coverage")
        for jt in self.cfg["jump_tables"]:
            bank = jt["bank"]
            lo, hi = int(str(jt["lo"]), 16), int(str(jt["hi"]), 16)
            stride = jt.get("stride") or (2 if hi == lo + 1 else 1)
            for i in range(jt["count"]):
                t = self.byte(bank, lo + i * stride) | (self.byte(bank, hi + i * stride) << 8)
                if jt.get("rts"):
                    t = (t + 1) & 0xFFFF
                self.add_entry((region_bank(bank, t), t), "table")

    # ---------- body exploration + dataflow ----------
    def same_region(self, a, b):
        return (a >= 0xC000) == (b >= 0xC000)

    def explore(self, f):
        """Compute body and run bank dataflow. Returns set of new entries."""
        new = set()
        fbank, faddr = f.loc
        start_bank = ENTRY if fbank == FIXED else fbank
        states = {faddr: State(start_bank)}
        work = [faddr]
        body = set()
        calls, exits, unresolved = [], [], []
        ret_banks = []
        tables = []

        def resolve(b):
            if b == ENTRY:
                return f.entry_bank if f.entry_bank not in (UNSET,) else None
            return b

        def flow(addr, st):
            old = states.get(addr)
            if old is None:
                states[addr] = st
                work.append(addr)
            else:
                j = old.join(st)
                if j.key() != old.key():
                    states[addr] = j
                    work.append(addr)

        def transfer_target(st, target):
            """Bank context for a jump/call target."""
            if target >= 0xC000:
                return FIXED
            if target >= 0x8000:
                if fbank != FIXED:
                    return fbank
                return resolve(st.bank)
            return None

        def apply_summary(st, callee):
            s = st.copy()
            s.a = s.x = s.y = None
            s.srca = None
            s.zp = {}
            s.stack = ()
            summ = self.funcs[callee].summary if callee in self.funcs else None
            if summ == UNSET or summ == "keep":
                pass  # optimistic until summary known
            elif isinstance(summ, tuple):
                s.bank = summ[1]
            else:
                s.bank = None
            return s

        def tail(addr, st, kind, target_loc):
            exits.append((addr, kind, target_loc))
            if target_loc and target_loc in self.funcs and self.funcs[target_loc].loc[0] == FIXED:
                ret_banks.append(apply_summary(st, target_loc).bank)
            elif kind in ("jump", "fall"):
                ret_banks.append(None)

        while work:
            addr = work.pop()
            st = states[addr]
            loc = (fbank, addr)
            ins = self.decode(loc)
            body.add(addr)
            if ins is None:
                continue
            s = st.copy()
            mn, mode, op = ins.mn, ins.mode, ins.operand
            nxt = addr + ins.size

            # ---- abstract effects ----
            if mn == "LDA":
                s.a = op if mode == "imm" else None
                s.srca = None
                if mode in ("abx", "aby") and op >= 0x8000:
                    s.srca = ("tbl", op, mode[2])
                elif mode == "abs" and op >= 0x8000:
                    s.srca = ("abs", op)
            elif mn == "LDX":
                s.x = op if mode == "imm" else None
            elif mn == "LDY":
                s.y = op if mode == "imm" else None
            elif mn == "TAX":
                s.x = s.a
            elif mn == "TAY":
                s.y = s.a
            elif mn == "TXA":
                s.a, s.srca = s.x, None
            elif mn == "TYA":
                s.a, s.srca = s.y, None
            elif mn == "INX":
                s.x = None if s.x is None else (s.x + 1) & 0xFF
            elif mn == "DEX":
                s.x = None if s.x is None else (s.x - 1) & 0xFF
            elif mn == "INY":
                s.y = None if s.y is None else (s.y + 1) & 0xFF
            elif mn == "DEY":
                s.y = None if s.y is None else (s.y - 1) & 0xFF
            elif mn == "PHA":
                s.stack = (s.stack + (s.srca if s.srca else ("val", s.a),))[-8:]
            elif mn in ("PLA",):
                s.stack = s.stack[:-1]
                s.a, s.srca = None, None
            elif mn in ("PHP",):
                s.stack = (s.stack + (("p",),))[-8:]
            elif mn in ("PLP",):
                s.stack = s.stack[:-1]
            elif mn in ("STA", "STX", "STY"):
                val = {"STA": s.a, "STX": s.x, "STY": s.y}[mn]
                if mode in ("abs", "abx", "aby") and op >= 0x8000:
                    ea = op
                    if mode == "abx":
                        ea = None if s.x is None else op + s.x
                    elif mode == "aby":
                        ea = None if s.y is None else op + s.y
                    if ea is not None and val is not None and ea <= 0xFFFF:
                        s.bank = val & self.byte(FIXED if ea >= 0xC000 else fbank, ea) & 7
                    else:
                        s.bank = None
                elif mode == "zp" and mn == "STA":
                    if s.srca:
                        s.zp[op] = s.srca
                    else:
                        s.zp.pop(op, None)
                elif mode == "zp":
                    s.zp.pop(op, None)
            elif mn in ("ADC", "SBC", "AND", "ORA", "EOR", "ASL", "LSR", "ROL", "ROR") and mode in ("imm", "zp", "zpx", "abs", "abx", "aby", "izx", "izy", "acc"):
                if mode == "acc" or mn in ("ADC", "SBC", "AND", "ORA", "EOR"):
                    s.a, s.srca = None, None
                if mode == "zp":
                    s.zp.pop(op, None)
            elif mn in ("INC", "DEC") and mode == "zp":
                s.zp.pop(op, None)
            elif mn == "TXS":
                if self.add_entry((fbank, nxt), "txs"):
                    new.add((fbank, nxt))

            # ---- control flow ----
            if mn == "JSR":
                tb = transfer_target(s, op)
                if tb is None:
                    unresolved.append((addr, "JSR $%04X with unknown bank" % op))
                    callee = None
                else:
                    callee = (tb, op)
                    if self.add_entry(callee, "jsr"):
                        new.add(callee)
                    if callee not in self.funcs:
                        callee = None
                calls.append((addr, callee, op, resolve(s.bank) if fbank == FIXED else fbank))
                if callee in self.inline_table_fns:
                    for t in self.inline_table(f, nxt, tables):
                        if self.add_entry(t, "table"):
                            new.add(t)
                    exits.append((addr, "inline-table", None))
                    ret_banks.append(None)
                    continue
                after = apply_summary(s, callee) if callee else s.copy()
                if callee is None:
                    after.bank = None
                if callee and callee[1] < 0xC000 and fbank == FIXED:
                    # banked code returning: assume it keeps the bank
                    after.bank = s.bank
                flow(nxt, after)
            elif mn in BRANCHES:
                for t in (ins.target, nxt):
                    if not self.same_region(t, addr) or (t != faddr and (fbank, t) in self.entries):
                        tl = (region_bank(fbank, t), t) if self.same_region(t, addr) else (transfer_target(s, t), t)
                        if tl[0] is not None and self.add_entry(tl, "xregion"):
                            new.add(tl)
                        tail(addr, s, "branch", tl)
                    else:
                        flow(t, s.copy())
            elif mn == "JMP" and mode == "abs":
                t = op
                if not self.same_region(t, addr) or (t != faddr and (fbank, t) in self.entries):
                    tb = transfer_target(s, t)
                    tl = (tb, t)
                    if tb is None:
                        unresolved.append((addr, "JMP $%04X with unknown bank" % t))
                    elif self.add_entry(tl, "xregion"):
                        new.add(tl)
                    tail(addr, s, "jump", tl if tb is not None else None)
                else:
                    flow(t, s)
            elif mn == "JMP" and mode == "ind":
                tgt = self.jump_table_from_ptr(f, s, op, tables, addr)
                for t in tgt:
                    if self.add_entry(t, "table"):
                        new.add(t)
                exits.append((addr, "ind", None))
                ret_banks.append(None)
            elif mn == "RTS":
                if len(s.stack) >= 2 and s.stack[-1][0] == "tbl" and s.stack[-2][0] == "tbl":
                    tgt = self.rts_table(f, s, tables, addr)
                    for t in tgt:
                        if self.add_entry(t, "table"):
                            new.add(t)
                    exits.append((addr, "rts-table", None))
                    ret_banks.append(None)
                else:
                    ret_banks.append(s.bank)
            elif mn in ("RTI", "BRK"):
                pass
            else:
                if not self.same_region(nxt, addr) or (fbank, nxt) in self.entries and nxt != faddr:
                    tl = (region_bank(fbank, nxt), nxt)
                    if self.same_region(nxt, addr) and tl in self.entries:
                        tail(addr, s, "fall", tl)
                    else:
                        tail(addr, s, "fall", None)
                else:
                    flow(nxt, s)

        f.body = sorted(body)
        f.calls = calls
        f.exits = exits
        f.unresolved = unresolved
        # summary
        summ = UNSET
        for b in ret_banks:
            if b == ENTRY:
                v = "keep"
            elif b is None:
                v = None
            else:
                v = ("set", b)
            if summ == UNSET:
                summ = v
            elif summ != v:
                summ = None
        if fbank != FIXED:
            summ = "keep"
        f.summary = summ
        self.tables.extend(tables)
        return new

    def _table_targets(self, f, bank_ctx, lo, hi, idx_stride, rts, tables, site):
        """Enumerate a table of code pointers. Returns list of locs."""
        out = []
        if hi == lo + 1:
            stride, count = 2, 128
        else:
            stride = 1
            count = hi - lo if 0 < hi - lo <= 128 else 32
        limit = 0x10000
        for i in range(count):
            a_lo, a_hi = lo + i * stride, hi + i * stride
            if a_hi > 0xFFFF or a_lo < 0x8000 or a_hi >= limit:
                break
            if (a_lo >= 0xC000) != (lo >= 0xC000):
                break
            tb = FIXED if a_lo >= 0xC000 else bank_ctx
            if tb is None:
                break
            t = self.byte(tb, a_lo) | (self.byte(tb, a_hi) << 8)
            if rts:
                t = (t + 1) & 0xFFFF
            ttb = region_bank(bank_ctx, t)
            if ttb is None or not self.valid_code((ttb, t)):
                break
            out.append((ttb, t))
            # a table usually ends where the first code it points to begins
            if t > lo and (t >= 0xC000) == (lo >= 0xC000):
                limit = min(limit, t)
        if out:
            tables.append({"site": fmt_loc((f.loc[0], site)), "lo": "%04X" % lo, "hi": "%04X" % hi,
                           "bank": bank_ctx, "count": len(out), "rts": rts})
        return out

    def inline_table(self, f, start, tables):
        """Word table right after a JSR; ends where the first target begins."""
        bank = f.loc[0]
        out = []
        pos, limit = start, start + 128
        while pos < limit and pos + 1 <= 0xFFFF:
            if (pos >= 0xC000) != (start >= 0xC000):
                break
            t = self.byte(bank, pos) | (self.byte(bank, pos + 1) << 8)
            tb = region_bank(bank, t)
            if tb is None or not self.valid_code((tb, t)):
                break
            out.append((tb, t))
            pos += 2
            if tb == bank:
                limit = min(limit, min(x[1] for x in out if x[0] == bank and x[1] >= start) if any(
                    x[0] == bank and x[1] >= start for x in out) else limit)
        if out:
            tables.append({"site": fmt_loc((bank, start)), "lo": "%04X" % start, "hi": "%04X" % (start + 1),
                           "bank": bank, "count": len(out), "rts": False, "inline": True})
        return out

    def detect_inline_table_fn(self, f):
        """Pops its return address (2 PLA before any push/call) and ends in JMP (ind)."""
        bank, addr = f.loc
        pulls = 0
        for _ in range(16):
            ins = self.decode((bank, addr))
            if ins is None:
                return False
            if ins.mn == "PLA":
                pulls += 1
            elif ins.mn in ("PHA", "PHP", "JSR", "RTS", "RTI", "BRK") or ins.mn in BRANCHES:
                break
            elif ins.mn == "JMP":
                return pulls >= 2 and ins.mode == "ind"
            addr += ins.size
        if pulls < 2:
            return False
        return any(self.decode((bank, a)) and self.decode((bank, a)).mn == "JMP" and
                   self.decode((bank, a)).mode == "ind" for a in f.body)

    def jump_table_from_ptr(self, f, s, ptr, tables, site):
        if ptr > 0xFE:
            return []
        lo_src, hi_src = s.zp.get(ptr), s.zp.get(ptr + 1)
        if not lo_src or not hi_src or lo_src[0] != "tbl" or hi_src[0] != "tbl":
            return []
        bank_ctx = f.loc[0] if f.loc[0] != FIXED else (f.entry_bank if f.entry_bank not in (UNSET,) else None)
        if s.bank not in (ENTRY, None) and f.loc[0] == FIXED:
            bank_ctx = s.bank
        return self._table_targets(f, bank_ctx, lo_src[1], hi_src[1], 1, False, tables, site)

    def rts_table(self, f, s, tables, site):
        hi_src, lo_src = s.stack[-2], s.stack[-1]
        bank_ctx = f.loc[0] if f.loc[0] != FIXED else (f.entry_bank if f.entry_bank not in (UNSET,) else None)
        if s.bank not in (ENTRY, None) and f.loc[0] == FIXED:
            bank_ctx = s.bank
        return self._table_targets(f, bank_ctx, lo_src[1], hi_src[1], 1, True, tables, site)

    # ---------- driver ----------
    def run(self, max_rounds=40):
        self.seed()
        for rnd in range(max_rounds):
            self.tables = []
            before = (len(self.entries),
                      tuple((k, self.funcs[k].summary, self.funcs[k].entry_bank) for k in sorted(self.funcs)))
            # fixed-bank functions: entry bank state = join over callers
            entry_banks = {}
            for f in list(self.funcs.values()):
                for (_site, callee, _t, bank_at) in f.calls:
                    if callee and callee[0] == FIXED:
                        entry_banks[callee] = join(entry_banks.get(callee, UNSET), bank_at)
                for (_site, kind, tl) in f.exits:
                    if tl and tl[0] == FIXED and f.loc[0] != FIXED:
                        entry_banks[tl] = join(entry_banks.get(tl, UNSET), f.loc[0])
            for loc, f in self.funcs.items():
                if loc[0] == FIXED:
                    eb = entry_banks.get(loc, UNSET)
                    if self.entries[loc] in ("reset", "nmi", "irq", "coverage", "config", "txs", "table"):
                        eb = join(eb, None) if eb != UNSET else None
                    f.entry_bank = eb
            for loc in sorted(self.funcs):
                self.explore(self.funcs[loc])
            for loc, fn in self.funcs.items():
                if fn.body and self.detect_inline_table_fn(fn):
                    self.inline_table_fns.add(loc)
            self.split_shared()
            after = (len(self.entries),
                     tuple((k, self.funcs[k].summary, self.funcs[k].entry_bank) for k in sorted(self.funcs)))
            if after == before:
                break
        # final exploration with the final entry set
        self.tables = []
        for loc in sorted(self.funcs):
            self.explore(self.funcs[loc])
        assert not self.split_shared(), "bodies still overlap"
        return self

    def split_shared(self):
        """Promote code reachable from several bodies to its own entry."""
        owners = {}
        for loc, f in self.funcs.items():
            for a in f.body:
                owners.setdefault((loc[0], a), []).append(loc)
        shared = {k for k, v in owners.items() if len(v) > 1}
        if not shared:
            return False
        # heads: shared addresses not reached by fallthrough from another shared insn
        heads = set()
        for loc in shared:
            bank, a = loc
            preds_shared = False
            for back in (1, 2, 3):
                p = (bank, a - back)
                ins = self.decode(p)
                if p in shared and ins and ins.size == back and ins.mn not in ("JMP", "RTS", "RTI", "BRK"):
                    preds_shared = True
            if not preds_shared:
                heads.add(loc)
        changed = False
        for h in sorted(heads):
            if self.add_entry(h, "shared"):
                changed = True
        if not changed:
            # every shared address already an entry? then just pick the lowest
            for h in sorted(shared):
                if self.add_entry(h, "shared"):
                    return True
        return changed

    # ---------- reporting ----------
    def code_bytes(self):
        """Map (bank, addr) -> insn start covering bytes."""
        owner = {}
        for loc, f in self.funcs.items():
            for a in f.body:
                ins = self.decode((loc[0], a))
                if ins is None:
                    continue
                for i in range(ins.size):
                    owner.setdefault((loc[0], a + i), (loc[0], a))
        return owner

    def stats(self):
        owner = self.code_bytes()
        per_bank = [0] * 8
        for (b, a) in owner:
            per_bank[b] += 1
        cov_missing = [loc for loc in self.cov_exec if loc not in owner]
        unresolved = [(fmt_loc((f.loc[0], s)), t) for f in self.funcs.values() for (s, t) in f.unresolved]
        return {
            "functions": len(self.funcs),
            "code_bytes_per_bank": per_bank,
            "code_bytes_total": sum(per_bank),
            "coverage_insns": len(self.cov_exec),
            "coverage_not_in_static_code": len(cov_missing),
            "unresolved": unresolved,
            "jump_tables": len(self.tables),
        }

    def name(self, loc):
        if loc in self.names:
            return self.names[loc]
        if loc in self.funcs:
            return "f_%d_%04X" % loc
        return None

    def to_json(self):
        return {
            "functions": [
                {
                    "loc": fmt_loc(loc),
                    "name": self.name(loc),
                    "reason": self.entries[loc],
                    "entry_bank": f.entry_bank if f.entry_bank != UNSET else None,
                    "summary": f.summary if f.summary != UNSET else None,
                    "body": ["%04X" % a for a in f.body],
                }
                for loc, f in sorted(self.funcs.items())
            ],
            "jump_tables": self.tables,
        }


# ---------- listing ----------
def write_listing(an, outdir):
    os.makedirs(outdir, exist_ok=True)
    syms = Symbols(an.cfg)
    owner = an.code_bytes()
    starts = {}
    for loc, f in an.funcs.items():
        for a in f.body:
            ins = an.decode((loc[0], a))
            if ins:
                starts[(loc[0], a)] = ins
    # branch/jump targets get local labels
    targets = set()
    for (b, a), ins in starts.items():
        t = ins.target
        if t is not None and ins.mn != "JSR":
            tb = region_bank(b, t) if (t >= 0xC000) == (a >= 0xC000) else None
            if tb is not None:
                targets.add((tb, t))

    data_ranges = set()
    for r in an.cfg["data"]:
        b, rng = r.split(":")
        s0, e0 = (int(x, 16) for x in rng.split("-"))
        for a in range(s0, e0 + 1):
            data_ranges.add((int(b), a))
    emitted = {loc for loc, ins in starts.items()
               if loc not in data_ranges and all(owner.get((loc[0], loc[1] + i)) == loc for i in range(ins.size))}

    def label_for(loc):
        if loc not in emitted:
            return None
        n = an.name(loc)
        if n:
            return n
        if loc in targets:
            return "L_%d_%04X" % loc
        return None

    for bank in range(8):
        base = 0xC000 if bank == FIXED else 0x8000
        lines = ["; Mega Man (USA) - bank %d ($%04X-$%04X)" % (bank, base, base + 0x3FFF),
                 "; generated by tools/disasm.py", ""]
        for name, (addr, size) in sorted(syms.defs.items(), key=lambda kv: kv[1]):
            lines.append("%-16s = $%04X%s" % (name, addr, "  ; %d bytes" % size if size > 1 else ""))
        lines += ["", "        .bank %d" % bank, "        .org $%04X" % base, ""]
        a = base
        pending_data = []

        def flush():
            for i in range(0, len(pending_data), 16):
                chunk = pending_data[i:i + 16]
                lines.append("        .db " + ",".join("$%02X" % x for _, x in chunk) +
                             "  ; %04X" % chunk[0][0])
            pending_data.clear()

        while a < base + 0x4000:
            loc = (bank, a)
            ins = starts.get(loc)
            if ins and loc in emitted:
                flush()
                lab = label_for(loc)
                if lab:
                    if loc in an.funcs:
                        lines.append("")
                        lines.append("; ---- %s (%s) ----" % (lab, an.entries[loc]))
                    lines.append("%s:" % lab)

                def lab16(x, ins=ins, a=a):
                    if ins.mode in ("rel",) or (ins.mn in ("JMP", "JSR") and ins.mode == "abs"):
                        same = (x >= 0xC000) == (a >= 0xC000)
                        tb = bank if same and x >= 0x8000 else (FIXED if x >= 0xC000 else None)
                        if tb is not None:
                            return label_for((tb, x))
                    return None
                def operand_label(x, ins=ins):
                    if ins.mode == "rel" or (ins.mn in ("JMP", "JSR") and ins.mode == "abs"):
                        return lab16(x)
                    if ins.mode in ("imm", "imp", "acc"):
                        return None
                    sym = syms.lookup(x)
                    if sym and ins.mode in ("abs", "abx", "aby", "ind") and x < 0x100:
                        sym = "a:" + sym   # keep the absolute encoding
                    return sym
                text = ins.fmt(operand_label)
                cmt = "%04X: %s" % (a, ins.bytes.hex(" ").upper())
                if ins.mn in ("JSR", "JMP") and ins.mode == "abs" and 0x8000 <= ins.operand < 0xC000 and bank == FIXED:
                    calls = [c for f in an.funcs.values() if f.loc[0] == FIXED for c in f.calls if c[0] == a]
                    if calls and calls[0][1]:
                        cmt += "  -> bank %d" % calls[0][1][0]
                    else:
                        cmt += "  -> bank ?"
                lines.append("        %-28s; %s" % (text, cmt))
                a += ins.size
            else:
                pending_data.append((a, an.byte(bank, a)))
                a += 1
        flush()
        with open(os.path.join(outdir, "bank%d.asm" % bank), "w") as f:
            f.write("\n".join(lines) + "\n")


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--rom", default=None)
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "asm"))
    ap.add_argument("--json", default=os.path.join(ROOT, "build", "codemap.json"))
    args = ap.parse_args()
    rom = Rom(args.rom) if args.rom else Rom()
    rom.check()
    an = Analyzer(rom).run()
    write_listing(an, args.out)
    os.makedirs(os.path.dirname(args.json), exist_ok=True)
    with open(args.json, "w") as f:
        json.dump(an.to_json(), f, indent=1)
    st = an.stats()
    print("functions: %d, jump tables: %d" % (st["functions"], st["jump_tables"]))
    print("code bytes per bank:", st["code_bytes_per_bank"], "total", st["code_bytes_total"],
          "(%.1f%% of PRG)" % (100.0 * st["code_bytes_total"] / 0x20000))
    print("runtime coverage insns: %d, not found statically: %d" % (st["coverage_insns"], st["coverage_not_in_static_code"]))
    print("unresolved transfers: %d" % len(st["unresolved"]))
    for u in st["unresolved"][:30]:
        print("  ", *u)


if __name__ == "__main__":
    main()
