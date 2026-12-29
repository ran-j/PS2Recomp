"""Check the timing vu_static_schedule.py settles, on small hand-written programs."""

import importlib.util
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from compile_vu_programs import PAIRS, Pair, Routine  # noqa: E402
from vu_flow_graph import components, partition  # noqa: E402
from vu_static_emit import RoutineWriter, StateTable  # noqa: E402
from vu_static_schedule import CLEAN, Return, Schedule, Unsupported, schedule_all  # noqa: E402

spec = importlib.util.spec_from_file_location("vu_programs", ROOT / "ps2xTest" / "data" / "vu_programs.py")
vu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vu)

NOP = (vu.LOWER_NOP, vu.UPPER_NOP)
END = [(vu.LOWER_NOP, vu.UPPER_NOP | vu.E_BIT), NOP]


def add(fd, fs, ft, dest=0xF):
    """ADD.dest VFfd, VFfs, VFft"""
    return vu.LOWER_NOP, vu.upper(0x28, dest, ft, fs, fd)


def lower(word):
    return word, vu.UPPER_NOP


def iaddiu(it, is_, value):
    return lower(vu.immediate15(0x08, it, is_, value))


def fmand(it, is_):
    return lower(vu.flag_register(0x1A, it, is_))


DIV = lower(vu.lower_special(0x38, 1, 2))
WAITQ = lower(vu.lower_special(0x3B))
ESADD = lower(vu.lower_special(0x70, 1, 0, 0xE))
WAITP = lower(vu.lower_special(0x7B))
XGKICK = lower(vu.lower_special(0x6C, 2))


def image(pairs, at=0):
    """A code image with pairs from index `at` on."""
    code = [Pair(*NOP) for _ in range(PAIRS)]
    for index, pair in enumerate(pairs, at):
        code[index] = Pair(*pair)
    return code


def schedule(pairs, state=CLEAN):
    return Schedule(Routine(image(pairs), 0), (state,)).finish()


def first_block(pairs, state=CLEAN):
    made = schedule(pairs, state)
    return made.nodes[made.entries[state]]


def cycles(pairs, state=CLEAN):
    return [issue.cycle for issue in first_block(pairs, state).issues]


class TimingTests(unittest.TestCase):
    def test_a_read_waits_for_the_write_before_it(self):
        self.assertEqual(cycles([add(3, 1, 2), add(4, 3, 1), *END])[:3], [0, 4, 5])
        # LQ takes four cycles, integer arithmetic and an address update one.
        self.assertEqual(cycles([lower(vu.memory(0x00, 0xF, 3, 0, 0)), add(4, 3, 1), *END])[:2], [0, 4])
        self.assertEqual(cycles([iaddiu(2, 0, 1), iaddiu(3, 2, 1), *END])[:2], [0, 1])
        self.assertEqual(cycles([lower(vu.lower_special(0x34, 2, 3, 0xF)), iaddiu(3, 2, 1), *END])[:2], [0, 1])

    def test_only_the_lanes_read_count(self):
        self.assertEqual(cycles([add(3, 1, 2, 0xC), add(4, 3, 1, 0x3), *END])[:2], [0, 1])
        self.assertEqual(cycles([add(3, 1, 2, 0xC), add(4, 3, 1, 0x6), *END])[:2], [0, 4])

    def test_the_divider_and_the_efu_are_waited_for(self):
        self.assertEqual(cycles([DIV, WAITQ, *END])[:2], [0, 7])
        self.assertEqual(cycles([DIV, DIV, *END])[:2], [0, 7])
        self.assertEqual(cycles([ESADD, WAITP, *END])[:2], [0, 11])
        # The EFU takes its next operation in the cycle before the result lands.
        self.assertEqual(cycles([ESADD, ESADD, WAITP, *END])[:3], [0, 10, 21])

    def test_a_result_landing_as_a_block_ends_is_put_in_place_there(self):
        # The branch's delay slot issues at 6, and Q lands at 7: too late for
        # the last pair, and no longer in flight for the next block.
        program = [DIV, *[NOP] * 4, lower(vu.branch(0x20, offset=1)), NOP, *END]
        node = first_block(program)
        self.assertEqual((node.length, node.landing), (7, (True, 0)))
        self.assertEqual(node.terminator[1][1].q, 0)
        node = first_block([DIV, *[NOP] * 3, lower(vu.branch(0x20, offset=1)), NOP, *END])
        self.assertEqual(node.landing, (False, 0))
        self.assertEqual(node.terminator[1][1].q, 1)

    def test_a_flag_read_sees_the_result_that_has_landed(self):
        node = first_block([add(3, 1, 2), NOP, add(4, 1, 2), NOP, NOP, NOP, fmand(2, 3), *END])
        self.assertEqual(node.issues[6].mac_source, 2)
        node = first_block([add(3, 1, 2), NOP, add(4, 1, 2), NOP, NOP, fmand(2, 3), *END])
        self.assertEqual(node.issues[5].mac_source, 0)
        # One block back only the newest result has a name.
        self.assertEqual(first_block([fmand(2, 3), *END]).issues[0].mac_source, -1)
        with self.assertRaises(Unsupported):
            schedule([fmand(2, 3), *END], CLEAN._replace(mac=(1, 2)))

    def test_a_branch_reads_the_integer_register_as_it_was_a_pair_before(self):
        taken = lower(vu.branch(0x29, 2, 3, 1))
        self.assertEqual(first_block([iaddiu(2, 0, 1), taken, NOP, *END]).issues[1].backup, 2)
        self.assertEqual(first_block([iaddiu(2, 0, 1), NOP, taken, NOP, *END]).issues[2].backup, 0)
        self.assertEqual(first_block([taken, NOP, *END], CLEAN._replace(backup=2)).issues[0].backup, 2)

    def test_a_kick_goes_on_in_the_state_each_wait_leaves(self):
        # The FMAC result is three cycles away when the kick could first issue.
        # The kick takes one, so waiting for the last cycle makes no difference.
        made = schedule([add(3, 1, 2), XGKICK, add(4, 3, 1), *END])
        kind, targets = made.nodes[made.entries[CLEAN]].terminator
        self.assertEqual(kind, "wait")
        self.assertEqual([made.nodes[target].issues[1].cycle for target in targets], [3, 2, 1])


class StateTests(unittest.TestCase):
    def test_states_no_pair_can_tell_apart_share_a_block(self):
        routine = Routine(image([add(4, 1, 2), NOP, NOP, NOP, *END]), 0)
        unread = CLEAN._replace(vf=(((9, 0), 2),))
        read = CLEAN._replace(vf=(((1, 0), 2),))
        made = Schedule(routine, (CLEAN, unread, read)).finish()
        self.assertEqual(made.entries[CLEAN], made.entries[unread])
        self.assertNotEqual(made.entries[CLEAN], made.entries[read])
        self.assertEqual(made.nodes[made.entries[read]].issues[0].cycle, 2)

    def test_code_that_needs_the_general_compiler_is_refused(self):
        load = lower(vu.memory(0x04, 0x8, 2, 0, 0))
        for program in ([lower(vu.flag_immediate(0x16, 2, 1)), *END],  # FSAND
                        [load, iaddiu(2, 0, 1), *END]):
            with self.assertRaises(Unsupported):
                schedule(program)


RETURN = lower(vu.branch(0x24, 0, vu.LINK))


def call(at, target):
    """BAL from pair `at` to pair `target`."""
    return lower(vu.branch(0x21, vu.LINK, 0, target - at - 1))


class CallTests(unittest.TestCase):
    """Which routines are entered in the state another one leaves."""

    def entered(self, *images):
        """The FMAC results in flight each routine is ready for, by its pair index and image."""
        routines_of = {}
        for number, parts in enumerate(images):
            code = [Pair(*NOP) for _ in range(PAIRS)]
            for at, pairs in parts.items():
                code[at:at + len(pairs)] = [Pair(*pair) for pair in pairs]
            found, work = {}, list(parts)
            while work:
                at = work.pop()
                if at not in found:
                    found[at] = Routine(code, at)
                    work.extend(found[at].calls)
            routines_of[number] = found
        schedules, failed = schedule_all(routines_of)
        self.assertFalse(failed)
        return {(at, number): {state.mac for state in schedules[routine.key()].entries}
                for number, routines in routines_of.items() for at, routine in routines.items()}

    def test_a_routine_is_entered_in_the_states_others_leave(self):
        code = image([add(3, 1, 2), call(1, 10), add(4, 1, 2), *END])
        code[10:13] = [Pair(*pair) for pair in (add(5, 3, 1), RETURN, NOP)]
        routines = {index: Routine(code, index) for index in (0, 3, 10)}
        schedules, failed = schedule_all({"image": routines})
        self.assertFalse(failed)
        called = schedules[routines[10].key()]
        entered = {state.mac: state for state in called.entries}
        self.assertEqual(set(entered), {(), (1, 3)})
        # VF3 is a cycle away, so the callee's first pair stalls for it.
        self.assertEqual(called.nodes[called.entries[entered[(1, 3)]]].issues[0].cycle, 1)
        self.assertEqual({state.mac for state in schedules[routines[3].key()].entries}, {(), (1,)})

    def test_a_return_goes_behind_the_calls_of_its_own_routine(self):
        entered = self.entered({0: [call(0, 20), NOP, call(2, 30), NOP, *END],
                                20: [add(3, 1, 2), RETURN, NOP], 30: [RETURN, add(3, 1, 2)]})
        self.assertEqual(entered[(2, 0)], {(), (1,)})
        self.assertEqual(entered[(4, 0)], {(), (3,)})

    def test_what_comes_behind_an_inner_call_returns_for_the_outer_one(self):
        entered = self.entered({0: [call(0, 20), NOP, *END], 20: [call(20, 30), NOP, RETURN, add(3, 1, 2)],
                                30: [RETURN, NOP]})
        self.assertEqual(entered[(2, 0)], {(), (3,)})
        self.assertEqual(entered[(22, 0)], {()})

    def test_parts_of_different_images_go_with_each_other(self):
        main = [call(0, 20), NOP, call(2, 30), NOP, *END]
        slow, fast = [RETURN, add(3, 1, 2)], [RETURN, NOP]
        entered = self.entered({0: main, 20: slow, 30: fast}, {0: main, 20: fast, 30: [add(4, 1, 2), *fast]})
        # The second image's part comes behind the first one's, whose result is two pairs further on by then.
        self.assertEqual(entered[(30, 1)], {(), (1,)})
        self.assertEqual(entered[(4, 0)], {(), (1,)})

    def test_a_jump_nothing_tells_about_can_lead_anywhere(self):
        elsewhere = lower(vu.branch(0x24, 0, 5))
        entered = self.entered({0: [call(0, 20), NOP, *END], 20: [elsewhere, add(3, 1, 2)]})
        self.assertTrue(all((3,) in states for states in entered.values()))
        through_a_register = lower(vu.branch(0x25, vu.LINK, 5))
        entered = self.entered({0: [through_a_register, add(3, 1, 2), *END], 20: [RETURN, NOP]})
        self.assertTrue(all((3,) in states for states in entered.values()))
        self.assertIn((1,), entered[(2, 0)])

    def test_a_jump_goes_where_its_block_says_and_returns_for_the_routine(self):
        jump = [iaddiu(5, 0, 30), lower(vu.branch(0x24, 0, 5)), add(3, 1, 2)]
        entered = self.entered({0: [call(0, 20), NOP, *END], 20: jump, 30: [RETURN, NOP]})
        self.assertEqual(entered[(30, 0)], {(), (3,)})
        self.assertEqual(entered[(20, 0)], {()})
        self.assertEqual(entered[(2, 0)], {(), (1,)})


class HandOverTests(unittest.TestCase):
    """What a routine leaves for code that was not scheduled with it."""

    def emit(self, pairs):
        made = schedule(pairs)
        states = StateTable({state for _, state in made.exits})
        return made, "\n".join(RoutineWriter("s_test", made, states, 256).write()), states

    def test_every_fmac_in_flight_and_the_one_before_are_passed_on(self):
        jump = vu.branch(0x24, 0, vu.LINK), add(5, 1, 2)[1]
        made, text, states = self.emit([add(3, 1, 2), NOP, NOP, NOP, add(4, 1, 2), jump, add(6, 1, 2)])
        (target, state), = made.exits
        self.assertEqual((target, state.mac), (Return(vu.LINK), (1, 2, 3)))
        for place in (1, 2, 3):
            self.assertIn(f"run.flags[{place}] = ", text)
        wanted = ", ".join(f"{{InFlight::Mac, 0u, 0u, {cycle}u}}" for cycle in (0, 1, 2, 3))
        self.assertIn(wanted, " ".join(states.write().split()))

    def test_a_block_too_short_to_hold_them_gets_them_from_the_one_before(self):
        jump = lower(vu.branch(0x24, 0, vu.LINK))
        # The loop's exit falls into a block of just the jump and its delay slot.
        program = [add(3, 1, 2), add(4, 1, 2), lower(vu.branch(0x29, 2, 3, -3)), add(5, 1, 2), jump, NOP]
        made, text, _ = self.emit(program)
        self.assertEqual({state.mac for _, state in made.exits}, {(1,)})
        self.assertIn("run.flags[1] = {fs1, ft1, acc1, ", text)

    def test_nothing_is_kept_when_all_flags_have_landed(self):
        jump = lower(vu.branch(0x24, 0, vu.LINK))
        _, text, _ = self.emit([add(3, 1, 2), add(4, 1, 2), NOP, NOP, jump, NOP])
        self.assertNotIn("run.flags[1]", text)


class FlowGraphTests(unittest.TestCase):
    GRAPH = {"a": ["b"], "b": ["c", "d"], "c": ["b"], "d": ["e"], "e": []}

    def test_components_are_the_loops(self):
        found = components(["a"], self.GRAPH.__getitem__)
        self.assertEqual(found["b"], frozenset("bc"))
        self.assertEqual(found["c"], frozenset("bc"))
        self.assertEqual([found[node] for node in "ade"], [frozenset(node) for node in "ade"])

    def test_a_loop_that_fits_stays_in_one_run(self):
        runs = partition(["a"], self.GRAPH.__getitem__, lambda node: 1, 2)
        self.assertEqual(sorted(sum(runs, [])), list("abcde"))
        self.assertTrue(all(len(run) <= 2 for run in runs))
        self.assertTrue(any(set(run) == {"b", "c"} for run in runs))

    def test_a_long_chain_does_not_need_recursion(self):
        chain = lambda node: [node + 1] if node < 5000 else []
        self.assertEqual(len(components([0], chain)), 5001)


if __name__ == "__main__":
    unittest.main()
