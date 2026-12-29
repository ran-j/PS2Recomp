"""Work out a VU1 routine's timing before it runs.

Whether a pair stalls, which flag result a flag read sees and when Q or P
arrives depend only on the pairs issued before it, so they can be settled at
build time. A block is scheduled once for every pipeline state it can be
entered with, and states no pair can tell apart are merged.

The one thing only the running program knows is how long an XGKICK waits for
the packet before it, so a schedule stops in front of each XGKICK and goes on
in the state that wait leaves behind.
"""

from collections import namedtuple

FMAC_LATENCY = 4

# Lanes are masks as in the instruction's dest field: x = 8, y = 4, z = 2, w = 1.
Usage = namedtuple("Usage", "vf_reads vf_write vi_reads vi_write acc_read acc_write latency vi_latency kind "
                            "delays_branch")
NO_USAGE = Usage((), None, (), 0, 0, 0, 0, 0, None, False)

BRANCHES = {0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F}
EFU_LATENCY = {0x70: 11, 0x71: 18, 0x72: 18, 0x73: 24, 0x74: 54, 0x75: 54, 0x76: 12, 0x78: 12, 0x79: 18,
               0x7A: 12, 0x7C: 29, 0x7D: 54, 0x7E: 44}
FDIV_LATENCY = {0x38: 7, 0x39: 7, 0x3A: 13}


class Unsupported(Exception):
    """Code the static compiler leaves to the general one."""


def lane(component):
    return 8 >> component


def lanes_of(mask):
    return [component for component in range(4) if mask & lane(component)]


def upper_code(upper):
    """The opcode, or 0x40 + the special code for the forms that use fd."""
    op = upper & 0x3F
    return op if op < 0x3C else 0x40 | (upper & 3) | ((upper >> 4) & 0x7C)


def lower_special(lower):
    return (lower & 3) | ((lower >> 4) & 0x7C)


def _reads(*accesses):
    """Merge accesses to one register, and drop empty ones."""
    merged = []
    for reg, mask in accesses:
        if mask == 0:
            continue
        for index, (seen, lanes) in enumerate(merged):
            if seen == reg:
                merged[index] = (reg, lanes | mask)
                break
        else:
            merged.append((reg, mask))
    return tuple(merged)


PRODUCT_SUMS = set(range(0x08, 0x10)) | {0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E}
CONVERSIONS = set(range(0x50, 0x58)) | {0x5D}  # ITOF, FTOI, ABS
UPPER_NOPS = {0x6F, 0x70}
CLIP = 0x5F
OPMULA = 0x6E
MAX_MIN = set(range(0x10, 0x18)) | {0x1D, 0x1F, 0x2B, 0x2F}


def upper_usage(upper):
    code = upper_code(upper)
    dest, ft, fs, fd = (upper >> 21) & 15, (upper >> 16) & 31, (upper >> 11) & 31, (upper >> 6) & 31
    if code in UPPER_NOPS:
        return NO_USAGE
    if code == CLIP:
        return NO_USAGE._replace(vf_reads=_reads((fs, 0xE), (ft, 0x1)), latency=FMAC_LATENCY, kind="clip")
    if code in CONVERSIONS:
        write = (ft, dest) if ft and dest else None
        return NO_USAGE._replace(vf_reads=_reads((fs, dest)), vf_write=write, latency=FMAC_LATENCY, kind="convert")
    op = code & 0x3F
    second = (0, 0)
    if op <= 0x1B:
        second = (ft, lane(op & 3))
    elif op >= 0x28:
        second = (ft, 0xE if op == 0x2E else dest)
    reads = _reads((fs, dest), second)
    acc_read = dest if op in PRODUCT_SUMS and code != OPMULA else 0
    # Without a dest lane nothing is written and no flags come out, but operands can still stall.
    kind = "idle" if dest == 0 else "maxmin" if code in MAX_MIN else "fmac"
    if code >= 0x40:
        return NO_USAGE._replace(vf_reads=reads, acc_read=acc_read, acc_write=dest, latency=FMAC_LATENCY, kind=kind)
    write = (fd, dest) if fd and dest else None
    return NO_USAGE._replace(vf_reads=reads, vf_write=write, acc_read=acc_read, latency=FMAC_LATENCY, kind=kind)


def lower_usage(lower):
    if lower in (0, 0x8000033C):
        return NO_USAGE
    op, dest = lower >> 25, (lower >> 21) & 15
    vft, vfs = (lower >> 16) & 31, (lower >> 11) & 31
    vit, vis, vid = vft & 15, vfs & 15, (lower >> 6) & 15
    first, second = lane((lower >> 21) & 3), lane((lower >> 23) & 3)

    def vi(*regs):
        return tuple(sorted({reg for reg in regs if reg}))

    def vf(reg):
        return (reg, dest) if reg and dest else None

    def use(kind, latency=0, **fields):
        return NO_USAGE._replace(kind=kind, latency=latency, **fields)

    def alu(reads, write):
        return use("alu", 1, vi_reads=reads, vi_write=write, delays_branch=True)

    if op == 0x00:
        return use("load", 4, vi_reads=vi(vis), vf_write=vf(vft))
    if op == 0x01:
        return use("store", 1, vi_reads=vi(vit), vf_reads=_reads((vfs, dest)))
    if op == 0x04:
        return use("load", 4, vi_reads=vi(vis), vi_write=vit)
    if op == 0x05:
        return use("store", 1, vi_reads=vi(vis, vit))
    if op in (0x08, 0x09):
        return alu(vi(vis), vit)
    if op in (0x10, 0x12, 0x13):
        return use("clip-read", 1, vi_write=1)
    if op == 0x11:
        return use("fcset", FMAC_LATENCY)
    if op in (0x18, 0x1A, 0x1B):
        return use("mac-read", 1, vi_reads=vi(vis), vi_write=vit)
    if op == 0x1C:
        return use("clip-read", 1, vi_write=vit)
    if op in BRANCHES:
        if op == 0x20:
            return use("branch")
        if op == 0x21:
            return use("branch", 1, vi_write=vit)
        if op == 0x24:
            return use("jump", vi_reads=vi(vis))
        if op == 0x25:
            return use("jump", 1, vi_reads=vi(vis), vi_write=vit)
        return use("branch", vi_reads=vi(vis, vit) if op in (0x28, 0x29) else vi(vis))
    if op != 0x40:
        return None
    direct = lower & 0x3F
    if direct in (0x30, 0x31, 0x34, 0x35):
        return alu(vi(vis, vit), vid)
    if direct == 0x32:
        return alu(vi(vis), vit)
    if direct < 0x3C:
        return None
    special = lower_special(lower)
    if special in (0x30, 0x31):
        return use("move", 4, vf_reads=_reads((vfs, 0xF if special == 0x31 else dest)), vf_write=vf(vft))
    if special in (0x34, 0x36):
        return use("load", 4, vi_latency=1, vi_reads=vi(vis), vi_write=vis, vf_write=vf(vft), delays_branch=True)
    if special in (0x35, 0x37):
        return use("store", 1, vi_reads=vi(vit), vi_write=vit, vf_reads=_reads((vfs, dest)), delays_branch=True)
    if special in (0x38, 0x3A):
        return use("fdiv", FDIV_LATENCY[special], vf_reads=_reads((vfs, first), (vft, second)))
    if special == 0x39:
        return use("fdiv", FDIV_LATENCY[special], vf_reads=_reads((vft, second)))
    if special == 0x3B:
        return use("waitq")
    if special == 0x3C:
        return use("alu", 1, vf_reads=_reads((vfs, first)), vi_write=vit, delays_branch=True)
    if special == 0x3D:
        return use("move", 4, vi_reads=vi(vis), vf_write=vf(vft))
    if special == 0x3E:
        return use("load", 4, vi_reads=vi(vis), vi_write=vit)
    if special == 0x3F:
        return use("store", 1, vi_reads=vi(vis, vit))
    if special == 0x64:
        return use("mfp", 4, vf_write=vf(vft))
    if special in (0x68, 0x69):
        return use("alu", 1, vi_write=vit)
    if special == 0x6C:
        return use("xgkick", 2, vi_reads=vi(vis))
    if special == 0x7B:
        return use("waitp")
    if special in EFU_LATENCY:
        mask = 0xE if special <= 0x73 else {0x74: 0xC, 0x75: 0xA, 0x76: 0xF}.get(special, first)
        return use("efu", EFU_LATENCY[special], vf_reads=_reads((vfs, mask)))
    return None


# What is still in flight, as the number of cycles until it lands, counted from
# the first cycle the next pair could issue in. All of it is sorted tuples, so
# that equal states compare equal.
#   vf      ((register, component), cycles) of pending VF lanes
#   vi      (register, cycles) of pending VI registers
#   clip    (cycles, bits it shifts into the clip register), oldest first
#   mac     cycles of pending FMAC flags, oldest first
#   q, p    cycles of a pending DIV, and of pending EFU results, oldest first
#   efu     cycles until the EFU takes another operation
#   backup  the VI register a conditional branch would still read the old value of
State = namedtuple("State", "vf vi clip mac q p efu backup")
CLEAN = State((), (), (), (), 0, (), 0, 0)


def later(state, cycles):
    """The same state seen some cycles further on, with nothing issued."""
    if cycles == 0:
        return state

    def left(items):
        return tuple((what, ready - cycles) for what, ready in items if ready > cycles)

    return State(left(state.vf), left(state.vi),
                 tuple((ready - cycles, bits) for ready, bits in state.clip if ready > cycles),
                 tuple(ready - cycles for ready in state.mac if ready > cycles), max(state.q - cycles, 0),
                 tuple(ready - cycles for ready in state.p if ready > cycles), max(state.efu - cycles, 0),
                 state.backup)


def longest(state):
    """Cycles until nothing in the state is in flight any more."""
    return max([0, state.q, state.efu] + [ready for _, ready in state.vf] + [ready for _, ready in state.vi]
               + [ready for ready, _ in state.clip] + list(state.mac) + list(state.p))


# One pair with everything about its timing settled.
#   cycle       when it issues, from the start of its block
#   commit_q    Q's pending result has arrived since the pair before
#   commit_p    how many pending P results have
#   clip_shift  for a clip flag read, the bits still in flight on top of what it sees
#   mac_source  for a MAC flag read, which FMAC result it sees: the position of
#               its pair in the block, or -1 for the last one before the block
#   backup      the VI register a conditional branch here reads the old value of
Issue = namedtuple("Issue", "index cycle commit_q commit_p clip_shift mac_source backup")


class Pipeline:
    """Issues pairs one after another from a given state, noting which of the
    state's items made a difference."""

    def __init__(self, state):
        self.start = state
        self.cycle = 0
        self.vf = dict(state.vf)
        self.vi = dict(state.vi)
        self.clip = list(state.clip)
        # The source of each pending result; only the newest one from before
        # the block can still be read later, so the others have no name.
        newest = len(state.mac) - 1
        self.mac = [(ready, -1 if index == newest else None) for index, ready in enumerate(state.mac)]
        self.mac_settled = None if state.mac else -1
        self.q = state.q
        self.p = list(state.p)
        self.efu = state.efu
        self.backup = state.backup
        self.count = 0
        self.old_vf, self.old_vi = set(self.vf), set(self.vi)
        self.used_vf, self.used_vi = set(), set()
        self.used_clip = self.used_efu = self.used_backup = False

    def issue(self, index, upper, lower):
        cycle = self.cycle
        for usage in (upper, lower):
            for reg, mask in usage.vf_reads:
                for component in lanes_of(mask):
                    key = (reg, component)
                    ready = self.vf.get(key, 0)
                    if ready > self.cycle and key in self.old_vf:
                        self.used_vf.add(key)
                    cycle = max(cycle, ready)
            for reg in usage.vi_reads:
                ready = self.vi.get(reg, 0)
                if ready > self.cycle and reg in self.old_vi:
                    self.used_vi.add(reg)
                cycle = max(cycle, ready)
        if lower.kind in ("fdiv", "waitq"):
            cycle = max(cycle, self.q)
        if lower.kind == "efu":
            self.used_efu |= self.efu > self.cycle
            cycle = max(cycle, self.efu)
        if lower.kind == "waitp":
            cycle = max([cycle] + self.p)

        commit_q = 0 < self.q <= cycle
        if commit_q:
            self.q = 0
        commit_p = sum(1 for ready in self.p if ready <= cycle)
        self.p = self.p[commit_p:]
        self.clip = [item for item in self.clip if item[0] > cycle]
        while self.mac and self.mac[0][0] <= cycle:
            self.mac_settled = self.mac.pop(0)[1]
        clip_shift, mac_source, backup = 0, None, 0
        if lower.kind == "clip-read":
            clip_shift = sum(bits for _, bits in self.clip)
            self.used_clip |= bool(self.clip)
            if clip_shift > 40:
                raise Unsupported("too many CLIP results in flight for one 64-bit register")
        if lower.kind == "mac-read":
            mac_source = self.mac_settled
            if mac_source is None:
                raise Unsupported(f"pair {index:#x} reads MAC flags from before the last result")
        # Register jumps read the current value; only conditional branches lag.
        if lower.kind == "branch" and self.backup in lower.vi_reads:
            backup = self.backup
            self.used_backup |= self.count == 0

        if lower.vf_write and not (upper.vf_write and upper.vf_write[0] == lower.vf_write[0]):
            self.write_vf(lower.vf_write, cycle + lower.latency)
        if upper.vf_write:
            self.write_vf(upper.vf_write, cycle + upper.latency)
        if lower.vi_write:
            # A branch would need the value from before a load that has not landed.
            if lower.delays_branch and self.vi.get(lower.vi_write, 0) > cycle:
                raise Unsupported("a VI register is overwritten while its load is pending")
            self.vi[lower.vi_write] = cycle + (lower.vi_latency or lower.latency)
            self.old_vi.discard(lower.vi_write)
        self.backup = lower.vi_write if lower.delays_branch else 0
        if upper.kind == "fmac":
            self.mac.append((cycle + FMAC_LATENCY, self.count))
        if lower.kind == "fcset":
            self.clip.append((cycle + FMAC_LATENCY, 24))
        elif upper.kind == "clip":
            self.clip.append((cycle + FMAC_LATENCY, 6))
        if lower.kind == "fdiv":
            self.q = cycle + lower.latency
        if lower.kind == "efu":
            self.p.append(cycle + lower.latency)
            self.efu = cycle + lower.latency - 1
        self.count += 1
        self.cycle = cycle + 1
        return Issue(index, cycle, commit_q, commit_p, clip_shift, mac_source, backup)

    def write_vf(self, write, ready):
        reg, mask = write
        for component in lanes_of(mask):
            self.vf[(reg, component)] = ready
            self.old_vf.discard((reg, component))

    def state(self):
        now = self.cycle

        def left(items):
            return tuple(sorted((what, ready - now) for what, ready in items.items() if ready > now))

        return State(left(self.vf), left(self.vi), tuple((ready - now, bits) for ready, bits in self.clip if ready > now),
                     tuple(ready - now for ready, _ in self.mac if ready > now), max(self.q - now, 0),
                     tuple(ready - now for ready in self.p if ready > now), max(self.efu - now, 0), self.backup)

    def landing(self):
        """What arrives too late for the last pair but is not in flight in state():
        whether Q's result does, and how many P results do."""
        return 0 < self.q <= self.cycle, sum(1 for ready in self.p if ready <= self.cycle)

    def observed(self):
        """The state entered with, less what could be left out without a pair noticing."""
        start, now = self.start, self.cycle
        keep_vf = self.used_vf | {key for key in self.old_vf if self.vf[key] > now}
        keep_vi = self.used_vi | {reg for reg in self.old_vi if self.vi[reg] > now}
        keep_clip = self.used_clip or any(ready > now for ready, _ in start.clip)
        # A read that had to tell these apart would have been refused.
        keep_mac = any(ready > now for ready in start.mac)
        return start._replace(vf=tuple(item for item in start.vf if item[0] in keep_vf),
                              vi=tuple(item for item in start.vi if item[0] in keep_vi),
                              clip=start.clip if keep_clip else (), mac=start.mac if keep_mac else (),
                              efu=start.efu if self.used_efu or start.efu > now or start.p else 0,
                              backup=start.backup if self.used_backup or self.count == 0 else 0)


# How a block is entered beyond its state.
START = "start"  # like any other
FREE = "free"    # PATH1 is known to be free, so an XGKICK here issues at once

# A block scheduled for one entry state. The key is (pair index, state, how it
# is entered), and the terminator says where to go on:
#   ("goto", key)
#   ("cond", key if taken, key if not)
#   ("wait", keys)      wait for PATH1; go on at the key for 0, 1, ... cycles
#                       waited, the last one also standing for longer waits
#   ("exit", pair index or None, state)  to another routine, None if a register says which
#   ("end", next pair index, cycles until all results have landed, pair index if
#           a conditional branch was taken or None)
# branch is the index of a branch issued by an earlier block whose delay slot this is.
# landing tells of the Q and P results to put in place at the end, as Pipeline.landing().
Node = namedtuple("Node", "key issues length landing terminator branch")

# The target of a jump that goes back behind the call that set this register.
Return = namedtuple("Return", "link")


class Schedule:
    """Every block variant of one routine, for the entry states given."""

    def __init__(self, routine, entry_states=(CLEAN,)):
        self.routine = routine
        self.pairs = routine.pairs
        self.usage = {}
        self.nodes = {}
        self.entries = {}         # entry state -> key of the block it starts at
        self.exits = set()        # (target pair index, Return or None if it can be anywhere, state)
        self.resolved = {}        # key as asked for -> key of the block that serves it
        # Register jumps and where they go, None if the block does not tell.
        self.jumps = {body[-2]: terminator[1] for body, terminator in routine.blocks.values()
                      if terminator[0] in ("call", "jump")}
        for state in entry_states:
            self.enter(state)

    def enter(self, state):
        """Add the variants needed to enter the routine in this state."""
        if state not in self.entries:
            self.entries[state] = self.block((self.routine.entry, state, START))

    def block(self, wanted):
        """Schedule a block and everything it leads to; returns the key serving it."""
        work = [wanted]
        while work:
            asked = work.pop()
            if asked in self.resolved:
                continue
            node = self.schedule(asked)
            self.resolved[asked] = node.key
            if node.key not in self.nodes:
                self.nodes[node.key] = node
                work.extend(successors(node))
        return self.resolved[wanted]

    def finish(self):
        """Point every terminator at the blocks that serve it."""
        for key, node in self.nodes.items():
            kind = node.terminator[0]
            if kind in ("goto", "cond"):
                targets = tuple(self.resolved[target] for target in node.terminator[1:])
                self.nodes[key] = node._replace(terminator=(kind, *targets))
            elif kind == "wait":
                targets = [self.resolved[target] for target in node.terminator[1]]
                while len(targets) > 1 and targets[-1] == targets[-2]:
                    targets.pop()
                self.nodes[key] = node._replace(terminator=("wait", tuple(targets)))
        return self

    def usage_of(self, index):
        found = self.usage.get(index)
        if found is None:
            pair = self.pairs[index]
            lower = NO_USAGE if pair.immediate else lower_usage(pair.lower)
            if lower is None or not pair.supported:
                raise Unsupported(f"pair {index:#x}")
            found = self.usage[index] = (upper_usage(pair.upper), lower)
        return found

    def kicks(self, index):
        return self.usage_of(index)[1].kind == "xgkick"

    def schedule(self, key):
        index, state, how = key
        pipeline = Pipeline(state)
        issues = []

        def issue(at):
            issues.append(pipeline.issue(at, *self.usage_of(at)))

        def finish(terminator, branch=None):
            served = (index_at_entry, pipeline.observed(), how)
            return Node(served, tuple(issues), pipeline.cycle, pipeline.landing(), terminator, branch)

        def wait(at, then):
            # Waiting is the same as everything in flight landing that much sooner.
            now = pipeline.state()
            return finish(("wait", tuple((at, later(now, cycles), then) for cycles in range(longest(now) + 1))))

        index_at_entry = index
        if how not in (START, FREE):
            # The delay slot of the pair at `how`, held back by its XGKICK.
            issue(index)
            return finish(self.leave(how, pipeline.state()), branch=how)
        while True:
            if self.routine.terminates(index):
                raise Unsupported(f"the routine leaves at pair {index:#x}")
            if self.kicks(index) and not (how == FREE and not issues):
                return wait(index, FREE)
            pair = self.pairs[index]
            issue(index)
            if pair.branch or pair.ebit:
                if self.kicks(index + 1):
                    return wait(index + 1, index)
                issue(index + 1)
                return finish(self.leave(index, pipeline.state()))
            index += 1
            if index in self.routine.blocks:
                return finish(("goto", (index, pipeline.state(), START)))

    def leave(self, index, state):
        """The terminator for a branch or E bit at index, once its delay slot has issued."""
        pair, after = self.pairs[index], index + 2
        if not pair.branch:
            return ("end", after, longest(state), None)
        op = pair.op
        if op in (0x24, 0x25):
            if pair.ebit:
                raise Unsupported("an E bit on a register jump")
            target = self.jumps[index]
            if target is None and op == 0x24:
                target = Return((pair.lower >> 11) & 15)
            self.exits.add((target, state))
            return ("exit", None, state)
        target = pair.branch_target(index)
        conditional = op not in (0x20, 0x21)
        if pair.ebit:
            return ("end", after if conditional else target, longest(state), target if conditional else None)
        if op == 0x21:
            self.exits.add((target, state))
            return ("exit", target, state)
        if conditional:
            return ("cond", (target, state, START), (after, state, START))
        return ("goto", (target, state, START))

    def pairs_scheduled(self):
        return sum(len(node.issues) for node in self.nodes.values())


def successors(node):
    kind = node.terminator[0]
    if kind in ("goto", "cond"):
        return list(node.terminator[1:])
    if kind == "wait":
        return list(node.terminator[1])
    return []


class CallGraph:
    """Where routines can go on, whichever of them are loaded together.

    versions maps a pair index to {key: routine}, all that were seen there.
    """

    def __init__(self, versions):
        self.places = set(versions)
        self.calls = set()  # (link register, pair index behind the call, callee or None)
        # What comes behind a call or a jump is still part of the routine that
        # was called, and returns for it.
        continued = set()
        for place, routines in versions.items():
            for routine in routines.values():
                for body, (kind, *where) in routine.blocks.values():
                    if kind == "call":
                        self.calls.add(((routine.pairs[body[-2]].lower >> 16) & 15, body[-1] + 1, where[0]))
                        continued.add((place, body[-1] + 1))
                    elif kind == "jump":
                        continued.add((place, where[0]))
        self.part_of = {place: {place} for place in versions}
        growing = True
        while growing:
            growing = False
            for place, later in continued:
                if later in self.places and not self.part_of[place] <= self.part_of[later]:
                    self.part_of[later] |= self.part_of[place]
                    growing = True

    def reached(self, place, target):
        """The pair indices an exit of a routine at `place` can lead to."""
        if isinstance(target, Return):
            behind = {behind for link, behind, callee in self.calls
                      if link == target.link and (callee is None or callee in self.part_of[place])}
            return behind & self.places or self.places
        return self.places if target is None else {target} & self.places


def schedule_all(routines_of):
    """Schedule the routines of several microcode images together.

    routines_of maps each image to its {pair index: routine}. A game can load
    the parts of a program in other combinations than the images show, so a
    routine is entered with nothing in flight, and in whatever state a routine
    of any image can go on there. Returns {routine key: Schedule}, leaving out
    routines that cannot be scheduled.
    """
    schedules, failed = {}, {}
    versions = {}
    for routines in routines_of.values():
        for place, routine in routines.items():
            versions.setdefault(place, {})[routine.key()] = routine
    graph = CallGraph(versions)

    def enter(place, state):
        for key, routine in versions[place].items():
            if key in failed:
                continue
            try:
                if key not in schedules:
                    schedules[key] = Schedule(routine)
                schedules[key].enter(state)
            except Unsupported as reason:
                failed[key] = str(reason)
                schedules.pop(key, None)

    for place in versions:
        enter(place, CLEAN)
    seen = set()
    while True:
        exits = {(schedule.routine.entry, *leaving) for schedule in schedules.values() for leaving in schedule.exits}
        exits -= seen
        if not exits:
            break
        seen |= exits
        for place, target, state in exits:
            for next_place in graph.reached(place, target):
                enter(next_place, state)
    for schedule in schedules.values():
        schedule.finish()
    return schedules, failed
