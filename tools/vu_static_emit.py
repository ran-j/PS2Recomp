"""Write the routines vu_static_schedule.py has timed as C++.

Registers live in local variables while a routine runs, and every scheduled
block becomes a label with straight-line code behind it, written against
ps2_vu1_scheduled.h. Results are assigned when their pair issues, since the
schedule already makes later pairs wait for them. Only what a pair can still
see the old value of is kept aside: Q, P, a branch's VI operand and flags.
"""

from vu_flow_graph import components, partition
from vu_static_schedule import (CLEAN, CLIP, CONVERSIONS, FREE, START, Unsupported, lane, lower_special,
                                successors, upper_code)

PC_MASK = 0x3FFF
# How a routine returns, see ps2_vu1_scheduled.h.
ENDED, LEAVES, CHUNK = 0x4000, 0x8000, 0xC000
# The longest XGKICK packet these routines send is all of VU memory, at two cycles a quadword.
MAX_WAIT = 2048

ALL_LANES = 0xF
Q_OPS = {0x1C, 0x20, 0x21, 0x24, 0x25}
I_OPS = {0x1D, 0x1E, 0x1F, 0x22, 0x23, 0x26, 0x27}
MAX_OPS = set(range(0x10, 0x14)) | {0x1D, 0x2B}
MIN_OPS = set(range(0x14, 0x18)) | {0x1F, 0x2F}
OUTER_PRODUCT = 0x2E
FRACTIONS = (0, 4, 12, 15)
ARITHMETIC = {}
for name, ops in (("add", {0, 1, 2, 3, 0x20, 0x22, 0x28}), ("sub", {4, 5, 6, 7, 0x24, 0x26, 0x2C}),
                  ("madd", {8, 9, 0xA, 0xB, 0x21, 0x23, 0x29}), ("msub", {0xC, 0xD, 0xE, 0xF, 0x25, 0x27, 0x2D}),
                  ("mul", {0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1E, 0x2A}), ("max", MAX_OPS), ("min", MIN_OPS)):
    ARITHMETIC.update(dict.fromkeys(ops, name))

COMPARISONS = {0x28: "{s} == {t}", 0x29: "{s} != {t}", 0x2C: "{s} < 0", 0x2D: "{s} > 0", 0x2E: "{s} <= 0", 0x2F: "{s} >= 0"}

# Variables besides the VF and VI registers: type, value on entry, how it is saved.
VARIABLES = {
    "acc": ("Vec", "load(state.acc)", "store(state.acc, acc)"),
    "q": ("Vec", "splat(state.q)", "state.q = component<0>(q)"),
    "p": ("Vec", "splat(state.p)", "state.p = component<0>(p)"),
    "imm": ("Vec", "splat(state.i)", "state.i = component<0>(imm)"),
    "clip": ("uint64_t", "run.clip", "run.clip = clip"),
    "status": ("uint32_t", "state.status", "state.status = status"),
    "target": ("uint32_t", "state.branchTarget", "state.branchTarget = target"),
    "nextQ": ("Vec", "run.pendingQ", "run.pendingQ = nextQ"),
    "nextDi": ("uint32_t", "run.pendingDi", "run.pendingDi = nextDi"),
    "nextP0": ("Vec", "run.pendingP0", "run.pendingP0 = nextP0"),
    "nextP1": ("Vec", "run.pendingP1", "run.pendingP1 = nextP1"),
    "branch": ("uint32_t", "run.branch", "run.branch = branch"),
    "backup": ("uint32_t", "run.backup", "run.backup = backup"),
    "flagFs": ("Vec", "run.flags[0].fs", "run.flags[0].fs = flagFs"),
    "flagFt": ("Vec", "run.flags[0].ft", "run.flags[0].ft = flagFt"),
    "flagAcc": ("Vec", "run.flags[0].acc", "run.flags[0].acc = flagAcc"),
    "flagOp": ("uint32_t", "run.flags[0].upper", "run.flags[0].upper = flagOp"),
}
FLAG_VARIABLES = ("flagFs", "flagFt", "flagAcc", "flagOp")


def number(value):
    return f"0x{value & 0xFFFFFFFF:X}u"


def pc(index):
    return (index * 8) & PC_MASK


def is_clean(word):
    """Whether arithmetic reads a float's bit pattern as it stands: no infinity, NaN or denormal."""
    exponent = (word >> 23) & 0xFF
    return exponent != 0xFF and (exponent != 0 or word & 0x7FFFFF == 0)


class StateTable:
    """Numbers the pipeline states routines leave, for ps2_vu1_scheduled.cpp."""

    def __init__(self, exits):
        self.numbers = {(CLEAN, True): 0}
        for state in sorted(exits):
            self.number(state)
        # The rest are only handed to the interpreter, so routines need no entry for them.
        self.entered = [state for state, _ in self.numbers]

    def number(self, state, history=True):
        """history tells whether run.flags has every FMAC in flight, or just the newest."""
        return self.numbers.setdefault((state, history or not state.mac), len(self.numbers))

    def write(self):
        items, first = [], []

        def add(kind, what, lanes, cycles):
            items.append(f"{{InFlight::{kind}, {what}u, {lanes}u, {cycles}u}}")

        for state, history in self.numbers:
            first.append(len(items))
            lanes = {}
            for (reg, component), cycles in state.vf:
                lanes[(reg, cycles)] = lanes.get((reg, cycles), 0) | lane(component)
            for (reg, cycles), mask in sorted(lanes.items()):
                add("Vf", reg, mask, cycles)
            for reg, cycles in state.vi:
                add("Vi", reg, 0, cycles)
            for cycles, bits in state.clip:
                add("Clip", bits, 0, cycles)
            # The flags in force until the oldest of them lands come first.
            for cycles in (0, *state.mac) if history and state.mac else state.mac[-1:]:
                add("Mac", 0, 0, cycles)
            if state.q:
                add("Q", 0, 0, state.q)
            for cycles in state.p:
                add("P", 0, 0, cycles)
            if state.efu:
                add("Efu", 0, 0, state.efu)
            if state.backup:
                add("Backup", state.backup, 0, 0)
        first.append(len(items))
        items = items or ["{InFlight::Vf, 0u, 0u, 0u}"]
        return ("constexpr InFlight kInFlight[] = {\n    " + ",\n    ".join(items) + "};\n"
                "constexpr uint16_t kInFlightFirst[] = {" + ", ".join(f"{index}u" for index in first) + "};\n")


class RoutineWriter:
    def __init__(self, name, schedule, states, max_pairs):
        self.name, self.schedule, self.states = name, schedule, states
        self.pairs, self.nodes = schedule.pairs, schedule.nodes
        self.follow = lambda key: successors(self.nodes[key])
        self.entries = list(dict.fromkeys(schedule.entries.values()))
        self.checked, self.margin = self.place_checks()
        self.raw = self.find_raw()
        self.fmacs = {key: [at for at, issue in enumerate(node.issues) if schedule.usage_of(issue.index)[0].kind == "fmac"]
                      for key, node in self.nodes.items()}
        self.history = self.find_history()
        self.chunks = partition(self.entries, self.follow, lambda key: len(self.nodes[key].issues), max_pairs)
        self.chunk_of = {key: index for index, chunk in enumerate(self.chunks) for key in chunk}
        # Where each chunk is entered: by other routines, or from another chunk.
        self.chunk_entries = [[] for _ in self.chunks]
        for key in self.entries:
            self.chunk_entries[self.chunk_of[key]].append(key)
        for chunk in self.chunks:
            for key in chunk:
                for target in self.follow(key):
                    entered = self.chunk_entries[self.chunk_of[target]]
                    if self.chunk_of[target] != self.chunk_of[key] and target not in entered:
                        entered.append(target)
        self.label = {key: f"b{number}" for number, key in enumerate(key for chunk in self.chunks for key in chunk)}

    def place_checks(self):
        """Blocks that look at the clock first, and the most cycles between two looks.

        A look belongs in every loop, and wherever an XGKICK may turn out not to be possible.
        """
        checked = {key for key in self.nodes if key[2] != START}
        order, state = [], {}
        for root in self.entries:
            if root in state:
                continue
            state[root] = "open"
            path = [(root, iter(self.follow(root)))]
            while path:
                key, targets = path[-1]
                target = next(targets, None)
                if target is None:
                    path.pop()
                    state[key] = "done"
                    order.append(key)
                elif target not in state:
                    state[target] = "open"
                    path.append((target, iter(self.follow(target))))
                elif state[target] == "open":
                    checked.add(target)
        cycles = {}
        for key in order:
            node = self.nodes[key]
            kind = node.terminator[0]
            tail = MAX_WAIT if kind == "wait" else node.terminator[2] if kind == "end" else 0
            cycles[key] = node.length + max([tail] + [tail + cycles[target] for target in self.follow(key)
                                                      if target not in checked])
        return checked, max(cycles.values()) + 1

    # Whatever runs next can read the MAC flags of any FMAC still in flight, or
    # the ones in force before those land. An exit leaves the operands of all of
    # them behind, and a block close to one passes on what the exit will need.

    def left_behind(self, key):
        """How many FMACs' operands, the newest included, a block has to leave behind."""
        node = self.nodes[key]
        if node.terminator[0] == "exit":
            pending = len(node.terminator[2].mac)
            return pending + 1 if pending else 1
        return max([1] + [self.history[target] for target in self.follow(key)])

    def find_history(self):
        """How many each block has to find on entry."""
        self.history = dict.fromkeys(self.nodes, 1)
        changed = True
        while changed:
            changed = False
            for key in self.nodes:
                wanted = self.left_behind(key) - len(self.fmacs[key])
                if wanted > self.history[key]:
                    self.history[key], changed = wanted, True
        return self.history

    def keep_history(self, out, key):
        """Leave the operands of all but the newest FMAC behind, the newest first."""
        fmacs = self.fmacs[key][::-1]
        for place in reversed(range(1, self.left_behind(key))) if fmacs else ():
            if place < len(fmacs):
                at = fmacs[place]
                upper = number(self.pairs[self.nodes[key].issues[at].index].upper)
                out.append(f"run.flags[{place}] = {{fs{at}, ft{at}, acc{at}, {upper}}};")
            elif place == len(fmacs):
                out.append(f"run.flags[{place}] = {{{', '.join(self.use(name) for name in FLAG_VARIABLES)}}};")
            else:
                out.append(f"run.flags[{place}] = run.flags[{place - len(fmacs)}];")

    # Which VF lanes can hold a bit pattern arithmetic must not take as it is.
    # Loads and integers can look like infinity, NaN or a denormal; whatever
    # the FMAC units, the divider and the EFU produce cannot.

    def find_raw(self):
        raw = {key: [0] * 32 for key in self.nodes}
        for key in self.entries:
            raw[key] = [0] + [ALL_LANES] * 31
        work = list(self.nodes)
        while work:
            key = work.pop()
            after = list(raw[key])
            for issue in self.nodes[key].issues:
                self.track(after, issue.index)
            for target in self.follow(key):
                merged = [old | new for old, new in zip(raw[target], after)]
                if merged != raw[target]:
                    raw[target] = merged
                    work.append(target)
        return raw

    def track(self, raw, index):
        pair = self.pairs[index]
        upper, lower = self.schedule.usage_of(index)
        writes = []
        if lower.vf_write:
            lanes = 0 if lower.kind == "mfp" else ALL_LANES
            if lower.kind == "move":
                special, source = lower_special(pair.lower), raw[(pair.lower >> 11) & 31]
                if special == 0x30:
                    lanes = source
                elif special == 0x31:
                    lanes = ((source << 1) & 0xE) | (source >> 3)
            writes.append((*lower.vf_write, lanes))
        if upper.vf_write:
            integer = 0x54 <= upper_code(pair.upper) <= 0x57
            if writes and writes[0][0] == upper.vf_write[0]:
                writes.clear()
            writes.append((*upper.vf_write, ALL_LANES if integer else 0))
        for reg, mask, lanes in writes:
            raw[reg] = (raw[reg] & ~mask) | (lanes & mask)

    # Variables, noted so that the function declares and saves the right ones.

    def use(self, name):
        self.variables.setdefault(name, False)
        return name

    def change(self, name):
        self.variables[name] = True
        return name

    def vi(self, reg):
        return self.use(f"i{reg}") if reg else "0u"

    def operand(self, reg, lanes, raw, reader="finite"):
        name = self.use(f"v{reg}")
        return f"{reader}({name})" if raw[reg] & lanes else name

    def set_vf(self, out, reg, mask, value):
        name = self.change(f"v{reg}")
        out.append(f"{name} = {value};" if mask == ALL_LANES else f"{name} = put<{mask}>({name}, {value});")

    def set_vi(self, out, reg, value):
        if reg:
            out.append(f"{self.change(f'i{reg}')} = {value};")

    # Control flow.

    def jump(self, target):
        chunk = self.chunk_of[target]
        if chunk == self.chunk:
            self.jumped.add(target)
            return f"goto {self.label[target]};"
        entry = self.chunk_entries[chunk].index(target)
        return f"{{ next = {number(CHUNK | entry | chunk << 16)}; goto out; }}"

    def leave_early(self, key):
        """Let the interpreter continue at a block once the budget is running out."""
        index, state, how = key
        out = [f"if (cycle(t) >= run.limit) [[unlikely]]", "{"]
        if how not in (START, FREE):
            # The branch or E bit before this delay slot has issued.
            branch = self.pairs[how]
            taken = "false"
            if branch.branch:
                conditional = branch.op >= 0x28
                taken = f"{self.use('branch')} != 0u" if conditional else "true"
                target = self.use("branch") if branch.op in (0x24, 0x25) else number(pc(branch.branch_target(how)))
                out.append(("    if (branch != 0u) " if conditional else "    ") + f"{self.change('target')} = {target};")
            out += [f"    state.branchPending = {taken};", "    state.branchDelay = 0u;",
                    f"    state.ebit = {'true' if branch.ebit else 'false'};"]
        number_left = self.states.number(state, self.history[key] > len(state.mac))
        out += [f"    next = {number(pc(index) | LEAVES | number_left << 16)};", "    goto out;", "}"]
        return out

    def terminate(self, out, node, div_pending, efu_pending, backup):
        kind, *rest = node.terminator
        time = (len(node.issues) << 32) + node.length
        branch = node.branch if node.branch is not None else \
            node.issues[-2].index if len(node.issues) > 1 and kind in ("goto", "cond", "exit", "end") else None
        branch = self.pairs[branch] if branch is not None and self.pairs[branch].branch else None
        at = node.branch if node.branch is not None else node.issues[-2].index if branch else None

        def take(target_index):
            return f"{self.change('target')} = {number(pc(target_index))};"

        if kind == "end":
            time += rest[1]
            if div_pending:
                self.land_q(out)
            if efu_pending:
                out.append(f"{self.change('p')} = {self.use(f'nextP{efu_pending - 1}')};")
        if time:
            out.append(f"t += 0x{time:X}ull;")
        if kind == "goto":
            if branch:
                out.append(take(branch.branch_target(at)))
            out.append(self.jump(rest[0]))
        elif kind == "cond":
            out.append(f"if ({self.use('branch')} != 0u) {{ {take(branch.branch_target(at))} {self.jump(rest[0])} }}")
            out.append(self.jump(rest[1]))
        elif kind == "wait":
            kick = self.pairs[rest[0][0][0]]
            keys = rest[0]
            out.append(f"const uint32_t waited = run.awaitPath1(cycle(t), {self.vi((kick.lower >> 11) & 15)});")
            out.append("t += waited;")

            def go_on(target):
                # Q and P results can land during the wait.
                before, after, landed = keys[0][1], target[1], []
                if before.q and not after.q:
                    self.land_q(landed)
                self.land_p(landed, len(before.p) - len(after.p), len(before.p))
                return " ".join(landed + [self.jump(target)])

            if len(keys) > 1:
                out += ["switch (waited)", "{"]
                out += [f"case {cycles}u: {go_on(target)}" for cycles, target in enumerate(keys[:-1])]
                out += [f"default: {go_on(keys[-1])}", "}"]
            else:
                out.append(self.jump(keys[0]))
        elif kind == "exit":
            target, state = rest
            where = self.use("branch") if target is None else number(pc(target))
            out.append(f"{self.change('target')} = {where};")
            out.append(f"next = {where} | {number(self.states.number(state) << 16)};")
            out.append("goto out;")
        else:
            after, _, taken = rest
            flags = ENDED | self.states.number(CLEAN._replace(backup=backup)) << 16
            if taken is not None:
                out.append(f"if ({self.use('branch')} != 0u) {{ {take(taken)} "
                           f"next = {number(pc(taken) | flags)}; goto out; }}")
            elif branch:
                out.append(take(after))
            out += [f"next = {number(pc(after) | flags)};", "goto out;"]

    # Instructions.

    def land_q(self, out):
        out.append(f"{self.change('q')} = {self.use('nextQ')};")
        out.append(f"{self.change('status')} = landDi(status, {self.use('nextDi')});")

    def land_p(self, out, count, pending):
        """Move the oldest count of the pending P results into place; returns how many are left."""
        for _ in range(count):
            out.append(f"{self.change('p')} = {self.use('nextP0')};")
            pending -= 1
            if pending:
                out.append(f"{self.change('nextP0')} = {self.use('nextP1')};")
        return pending

    def second_operand(self, upper, raw, reader="finite"):
        code, ft, dest = upper_code(upper) & 0x3F, (upper >> 16) & 31, (upper >> 21) & 15
        if code <= 0x1B:
            return f"splat<{code & 3}>({self.operand(ft, lane(code & 3), raw, reader)})"
        if code in Q_OPS:
            return self.use("q")
        if code in I_OPS:
            return self.use("imm")
        return self.operand(ft, 0xE if code == OUTER_PRODUCT else dest, raw, reader)

    def upper_value(self, upper, raw):
        code, fs, dest = upper_code(upper), (upper >> 11) & 31, (upper >> 21) & 15
        if code in CONVERSIONS:
            if code == 0x5D:
                return f"abs({self.operand(fs, dest, raw, 'normal')})"
            if code < 0x54:
                return f"fromInt<{FRACTIONS[code & 3]}>({self.use(f'v{fs}')})"
            return f"toInt<{FRACTIONS[code & 3]}>({self.operand(fs, dest, raw)})"
        op = code & 0x3F
        if op == OUTER_PRODUCT:
            if dest & 1:
                raise Unsupported("an outer product with a w result")
            left, right = f"yzx({self.operand(fs, 0xE, raw)})", f"zxy({self.second_operand(upper, raw)})"
            return f"mul({left}, {right})" if code >= 0x40 else f"msub({self.use('acc')}, {left}, {right})"
        name = ARITHMETIC[op]
        reader = "normal" if name in ("max", "min") else "finite"
        left, right = self.operand(fs, dest, raw, reader), self.second_operand(upper, raw, reader)
        accumulator = f"{self.use('acc')}, " if name in ("madd", "msub") else ""
        return f"{name}({accumulator}{left}, {right})"

    def flag_operands(self, upper):
        """What an FMAC's flags depend on, as the registers hold it."""
        code = upper_code(upper) & 0x3F
        left = self.use(f"v{(upper >> 11) & 31}")
        right = self.use("q" if code in Q_OPS else "imm" if code in I_OPS else f"v{(upper >> 16) & 31}")
        sums = ARITHMETIC.get(code) in ("madd", "msub") or upper_code(upper) == OUTER_PRODUCT
        return left, right, self.use("acc") if sums else left

    def lower(self, out, issue, lower, write, raw, efu_pending, branch_vi, flags):
        """One lower instruction. write is false if its VF result is dropped."""
        op, dest = lower >> 25, (lower >> 21) & 15
        vft, vfs = (lower >> 16) & 31, (lower >> 11) & 31
        vit, vis, vid = vft & 15, vfs & 15, (lower >> 6) & 15
        fsf, ftf = (lower >> 21) & 3, (lower >> 23) & 3
        imm11 = (lower & 0x7FF) - ((lower & 0x400) << 1)
        imm15 = (lower & 0x7FF) | ((lower >> 10) & 0x7800)
        now = f"cycle(t, {issue.cycle}u)"

        def offset(reg, amount):
            return f"{self.vi(reg)} + {number(amount)}" if amount else self.vi(reg)

        def load(address):
            if write:
                self.set_vf(out, vft, dest, f"load(data + address({address}))")

        def store(address, *statements):
            if dest:
                out.append(f"{{ const uint32_t at = address({address}); run.storing(at, {now}); " + " ".join(statements) + " }")

        def store_vf(address):
            store(address, f"storeLanes<{dest}>(data + at, {self.use(f'v{vfs}')});")

        def store_vi(address):
            store(address, *(f"store32(data + at + {component * 4}u, {self.vi(vit)} & 0xFFFFu);"
                             for component in range(4) if dest & lane(component)))

        def load_vi(address):
            component = next(component for component in range(4) if dest & lane(component) or component == 3)
            self.set_vi(out, vit, f"load16(data + address({address}) + {component * 4}u)")

        if lower in (0, 0x8000033C):
            return
        if op == 0x00:
            load(offset(vis, imm11))
        elif op == 0x01:
            store_vf(offset(vit, imm11))
        elif op == 0x04:
            load_vi(offset(vis, imm11))
        elif op == 0x05:
            store_vi(offset(vis, imm11))
        elif op == 0x08:
            self.set_vi(out, vit, offset(vis, imm15))
        elif op == 0x09:
            self.set_vi(out, vit, offset(vis, -imm15))
        elif op in (0x10, 0x12, 0x13, 0x1C):
            clip, wanted = f"static_cast<uint32_t>({self.use('clip')} >> {issue.clip_shift}u)", number(lower & 0xFFFFFF)
            if op == 0x10:
                self.set_vi(out, 1, f"({clip} & 0xFFFFFFu) == {wanted} ? 1u : 0u")
            elif op == 0x12:
                self.set_vi(out, 1, f"({clip} & {wanted}) != 0u ? 1u : 0u")
            elif op == 0x13:
                self.set_vi(out, 1, f"(({clip} | {wanted}) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u")
            else:
                self.set_vi(out, vit, f"{clip} & 0xFFFu")
        elif op == 0x11:
            out.append(f"{self.change('clip')} = clip << 24u | {number(lower & 0xFFFFFF)};")
        elif op in (0x18, 0x1A, 0x1B):
            if op == 0x18:
                self.set_vi(out, vit, f"({flags} & 0xFFFFu) == ({self.vi(vis)} & 0xFFFFu) ? 1u : 0u")
            else:
                self.set_vi(out, vit, f"{flags} {'&' if op == 0x1A else '|'} {self.vi(vis)}")
        elif op in (0x20, 0x21):
            self.set_vi(out, vit if op == 0x21 else 0, number(issue.index + 2))
        elif op in (0x24, 0x25):
            out.append(f"{self.change('branch')} = ({self.vi(vis)} & 0x7FFu) << 3u;")
            self.set_vi(out, vit if op == 0x25 else 0, number(issue.index + 2))
        elif op in COMPARISONS:
            s, t = (f"integer({branch_vi(reg)})" for reg in (vis, vit if op in (0x28, 0x29) else 0))
            out.append(f"{self.change('branch')} = {COMPARISONS[op].format(s=s, t=t)} ? 1u : 0u;")
        elif lower & 0x3F == 0x30:
            self.set_vi(out, vid, f"{self.vi(vis)} + {self.vi(vit)}")
        elif lower & 0x3F == 0x31:
            self.set_vi(out, vid, f"{self.vi(vis)} - {self.vi(vit)}")
        elif lower & 0x3F == 0x32:
            self.set_vi(out, vit, offset(vis, ((lower >> 6) & 0x1F) - ((lower >> 5) & 0x20)))
        elif lower & 0x3F == 0x34:
            self.set_vi(out, vid, f"{self.vi(vis)} & {self.vi(vit)}")
        elif lower & 0x3F == 0x35:
            self.set_vi(out, vid, f"{self.vi(vis)} | {self.vi(vit)}")
        else:
            special = lower_special(lower)
            if special in (0x30, 0x31):
                if write:
                    source = self.use(f"v{vfs}")
                    self.set_vf(out, vft, dest, source if special == 0x30 else f"rotate({source})")
            elif special == 0x34:
                load(self.vi(vis))
                self.set_vi(out, vis, offset(vis, 1))
            elif special == 0x35:
                store_vf(self.vi(vit))
                self.set_vi(out, vit, offset(vit, 1))
            elif special == 0x36:
                self.set_vi(out, vis, offset(vis, -1))
                load(self.vi(vis))
            elif special == 0x37:
                self.set_vi(out, vit, offset(vit, -1))
                store_vf(self.vi(vit))
            elif special in (0x38, 0x39, 0x3A):
                result = f"{self.change('nextQ')}, {self.change('nextDi')}"
                divisor = self.operand(vft, lane(ftf), raw)
                if special == 0x39:
                    out.append(f"squareRoot<{ftf}>({divisor}, {result});")
                else:
                    name = "divide" if special == 0x38 else "divideByRoot"
                    out.append(f"{name}<{fsf}, {ftf}>({self.operand(vfs, lane(fsf), raw)}, {divisor}, {result});")
            elif special in (0x3B, 0x7B):
                pass
            elif special == 0x3C:
                self.set_vi(out, vit, f"bits<{fsf}>({self.use(f'v{vfs}')})")
            elif special == 0x3D:
                if write:
                    self.set_vf(out, vft, dest, f"splatBits(static_cast<uint32_t>(integer({self.vi(vis)})))")
            elif special == 0x3E:
                load_vi(self.vi(vis))
            elif special == 0x3F:
                store_vi(self.vi(vis))
            elif special == 0x64:
                if write:
                    self.set_vf(out, vft, dest, self.use("p"))
            elif special in (0x68, 0x69):
                self.set_vi(out, vit, f"state.{'top' if special == 0x68 else 'itop'} & 0x3FFu")
            elif special == 0x6C:
                out.append(f"run.kick({self.vi(vis)}, {now});")
            else:
                result = self.change(f"nextP{efu_pending}")
                out.append(f"{result} = efuResult({number(lower)}, {self.use(f'v{vfs}')});")

    def block(self, key):
        node = self.nodes[key]
        state, raw = key[1], list(self.raw[key])
        out = self.leave_early(key) if key in self.checked else []
        issues = node.issues
        usages = [self.schedule.usage_of(issue.index) for issue in issues]
        # Flags are worked out from their FMAC's operands: for the reads in this
        # block, and for whatever reads those of its last ones later.
        fmacs = self.fmacs[key]
        last_fmac = fmacs[-1] if fmacs else None
        kept = {issue.mac_source for issue in issues if issue.mac_source is not None}
        kept.update(fmacs[-self.left_behind(key):])
        div_pending, efu_pending = state.q > 0, len(state.p)
        for at, issue in enumerate(issues):
            pair = self.pairs[issue.index]
            upper, lower = usages[at]
            lines = []
            if issue.commit_q:
                self.land_q(lines)
                div_pending = False
            efu_pending = self.land_p(lines, issue.commit_p, efu_pending)
            if at in kept:
                fs, ft, acc = self.flag_operands(pair.upper)
                lines.append(f"const Vec fs{at} = {fs}, ft{at} = {ft}, acc{at} = {acc};")

            # Both halves read the registers as they were before the pair.
            if upper.kind in ("fmac", "maxmin", "convert") and (upper.vf_write or upper.acc_write):
                lines.append(f"const Vec r{at} = {self.upper_value(pair.upper, raw)};")
            clips = upper_code(pair.upper) == CLIP and lower.kind != "fcset"
            if clips:
                position, limit = (f"v{(pair.upper >> shift) & 31}" for shift in (11, 16))
                lines.append(f"const uint32_t c{at} = outside({self.use(position)}, {self.use(limit)});")
            if lower.delays_branch and lower.vi_write:
                if at + 1 < len(issues):
                    if issues[at + 1].backup == lower.vi_write:
                        lines.append(f"const uint32_t old{at} = {self.vi(lower.vi_write)};")
                elif self.keeps_backup(node):
                    lines.append(f"{self.change('backup')} = {self.vi(lower.vi_write)};")

            if pair.immediate:
                value = f"literal(code + {number(issue.index * 8)})"
                lines.append(f"{self.change('imm')} = {value if is_clean(pair.lower) else f'normal({value})'};")
            else:
                def branch_vi(reg, issue=issue, at=at):
                    if reg == 0 or issue.backup != reg:
                        return self.vi(reg)
                    return f"old{at - 1}" if at else self.use("backup")

                flags = None
                if lower.kind == "mac-read":
                    source = issue.mac_source
                    if source >= 0:
                        flags = (f"macFlags<{number(self.pairs[issues[source].index].upper)}>"
                                 f"(run, fs{source}, ft{source}, acc{source})")
                    else:
                        flags = f"exactMac(run, {{{', '.join(self.use(name) for name in FLAG_VARIABLES)}}})"
                write = lower.vf_write and not (upper.vf_write and upper.vf_write[0] == lower.vf_write[0])
                self.lower(lines, issue, pair.lower, write, raw, efu_pending, branch_vi, flags)
                div_pending |= lower.kind == "fdiv"
                efu_pending += lower.kind == "efu"

            if upper.vf_write:
                self.set_vf(lines, *upper.vf_write, f"r{at}")
            elif upper.acc_write:
                mask = upper.acc_write
                accumulator = self.change("acc")
                lines.append(f"acc = r{at};" if mask == ALL_LANES else f"acc = put<{mask}>({accumulator}, r{at});")
            if clips:
                lines.append(f"{self.change('clip')} = clip << 6u | c{at};")
            self.track(raw, issue.index)
            if lines:
                out.append(f"// 0x{pc(issue.index):04X} at {issue.cycle}")
                out += lines

        self.keep_history(out, key)
        if last_fmac is not None:
            upper = number(self.pairs[issues[last_fmac].index].upper)
            for name, value in zip(FLAG_VARIABLES, (f"fs{last_fmac}", f"ft{last_fmac}", f"acc{last_fmac}", upper)):
                out.append(f"{self.change(name)} = {value};")
        if node.landing[0]:
            self.land_q(out)
            div_pending = False
        efu_pending = self.land_p(out, node.landing[1], efu_pending)
        backup = usages[-1][1].vi_write if usages and usages[-1][1].delays_branch else 0
        self.terminate(out, node, div_pending, efu_pending, backup)
        return out

    @staticmethod
    def keeps_backup(node):
        """Whether anything after the block can still ask for its last VI write's old value."""
        kind = node.terminator[0]
        if kind in ("goto", "cond", "wait"):
            return any(target[1].backup for target in successors(node))
        return True

    # Functions.

    def function(self, index, name, linkage=""):
        self.chunk, self.variables, self.jumped = index, {}, set()
        bodies = {key: self.block(key) for key in self.chunks[index]}
        entries = self.chunk_entries[index]
        dispatch = []
        if len(entries) > 1:
            dispatch = ["    switch (entry)", "    {"]
            dispatch += [f"    case {number}u: {self.jump(key)}" for number, key in enumerate(entries[1:], 1)]
            dispatch += [f"    default: {self.jump(entries[0])}", "    }"]
        elif entries[0] != self.chunks[index][0]:
            dispatch = [f"    {self.jump(entries[0])}"]

        lines = [f"{linkage}uint32_t {name}(ScheduledRun &run, [[maybe_unused]] uint32_t entry)", "{",
                 "    VU1State &state = run.state;", "    [[maybe_unused]] uint8_t *const data = run.data;",
                 "    [[maybe_unused]] const uint8_t *const code = run.code;", "    uint64_t t = run.time;",
                 "    uint32_t next;"]
        saves = []
        for variable in sorted(self.variables, key=lambda name: (name not in VARIABLES, name[0], len(name), name)):
            if variable in VARIABLES:
                kind, value, save = VARIABLES[variable]
            elif variable[0] == "v":
                kind, value = "Vec", f"load(state.vf[{variable[1:]}])"
                save = f"store(state.vf[{variable[1:]}], {variable})"
            else:
                kind, value = "uint32_t", f"static_cast<uint32_t>(state.vi[{variable[1:]}])"
                save = f"state.vi[{variable[1:]}] = integer({variable})"
            changed = self.variables[variable]
            lines.append(f"    {'' if changed else 'const '}{kind} {variable} = {value};")
            if changed:
                saves.append(f"    {save};")
        lines += dispatch
        for key, body in bodies.items():
            if key in self.jumped:
                lines.append(f"{self.label[key]}:")
            lines += ["    {"] + ["        " + line for line in body] + ["    }"]
        return lines + ["out:", "    run.time = t;"] + saves + ["    return next;", "}"]

    def write(self):
        if len(self.chunks) == 1:
            return self.function(0, self.name)
        # Optimizers take far longer than linear time on long functions, so a
        # long routine is cut into several, which hand over to one another.
        lines = []
        for index in range(len(self.chunks)):
            lines += self.function(index, f"{self.name}_c{index}", "static PS2_VU_NOINLINE ") + [""]
        starts = [CHUNK | self.chunk_entries[self.chunk_of[key]].index(key) | self.chunk_of[key] << 16
                  for key in self.entries]
        lines += [f"uint32_t {self.name}(ScheduledRun &run, uint32_t entry)", "{",
                  f"    static constexpr uint32_t starts[] = {{{', '.join(map(number, starts))}}};",
                  "    uint32_t next = starts[entry];", "    while ((next & kNextChunk) == kNextChunk)",
                  "        switch (next >> 16u)", "        {"]
        lines += [f"        {f'case {index}u' if index else 'default'}: next = {self.name}_c{index}(run, next & kNextPc); break;"
                  for index in reversed(range(len(self.chunks)))]
        return lines + ["        }", "    return next;", "}"]

    def entry_table(self):
        """Which way into the routine serves each state other routines leave."""
        return [self.entries.index(self.schedule.entries[state]) if state in self.schedule.entries else 0xFF
                for state in self.states.entered]


def loops_without_checks(writer):
    """Loops that would never look at the clock; there are none."""
    unchecked = lambda key: [target for target in writer.follow(key) if target not in writer.checked]
    parts = components(list(writer.nodes), unchecked)
    return [part for key, part in parts.items() if len(part) > 1 or key in unchecked(key)]
