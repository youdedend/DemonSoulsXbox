#!/usr/bin/env python3
"""Regression tests for tools/lift_opt.py (the post-lift code-generation passes).

    cd tools/tests && python3 -m unittest test_lift_opt        (about 3 s)
    python3 -m unittest discover -s tools/tests -p 'test_lift_opt.py'     (from the repository root)
    python3 tools/tests/test_lift_opt.py

(A bare `python3 -m unittest` in this directory also imports test_make_mods.py, which is a script that reads
four paths from sys.argv at import time and fails there; use the module name or -p as above.)

No third-party dependencies. Function bodies below are written in the lifter's exact output format
(copied from port/recompiled/ppu_recomp_*.cpp: 8-space indent, `{ int64_t a = ...; ... }` compares,
`if (((ctx->cr >> N) & 1)) goto loc_X;` branches, `ctx->lr = N; func_X(ctx); DRAIN_TRAMPOLINE(ctx);` calls).

Conventions used by the lifter that the tests rely on:
  * ctx->cr holds CR0 in the top nibble. A compare into CRn is `... << (28 - 4n)`; CR7 is `<< 0`.
  * bit k of a branch test `(ctx->cr >> k) & 1`: k % 4 == 3 is LT, 2 is GT, 1 is EQ, 0 is SO.
  * PowerPC ABI: CR0, CR1, CR5, CR6, CR7 are volatile (dead at calls and returns, except that varargs
    callees read CR6 at entry), CR2-4 are non-volatile (live at a return).

A test that reproduces a real defect of lift_opt.py is marked @unittest.expectedFailure with a comment
naming the defect and the fix; remove the decorator when the pass is fixed.
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)

import lift_opt as L  # noqa: E402

RECOMP = os.environ.get('LIFT_OPT_RECOMP') or os.path.join(ROOT, 'port', 'recompiled')
I = '        '

# ---------------------------------------------------------------------------------------------------
# line builders (exact lifter shapes)
# ---------------------------------------------------------------------------------------------------

LT, GT, EQ, SO = 3, 2, 1, 0
CRN = {'f0': 0, 'f1': 1, 'f2': 2, 'f3': 3, 'f4': 4, 'f5': 5, 'f6': 6, 'f7': 7}


def shift(f):
    return 28 - 4 * f


def cmp_imm(reg, imm, f=7, signed=True, width=32):
    """cmpwi / cmplwi / cmpdi crF, rREG, imm"""
    t = 'int64_t' if signed else 'uint64_t'
    c = ('int%d_t' if signed else 'uint%d_t') % width
    return (I + '{ %s a = (%s)ctx->gpr[%d]; %s b = (%s)%s; uint32_t cr_val = ((a < b) ? 8 : (a > b) ? 4 : 2); '
            'ctx->cr = (ctx->cr & ~(0xFu << %d)) | (cr_val << %d); }'
            % (t, c, reg, t, t if signed else c, imm, shift(f), shift(f)))


def cmp_reg(r1, r2, f=7, signed=True, width=32):
    """cmpw / cmplw crF, rA, rB"""
    t = 'int64_t' if signed else 'uint64_t'
    c = ('int%d_t' if signed else 'uint%d_t') % width
    return (I + '{ %s a = (%s)ctx->gpr[%d]; %s b = (%s)ctx->gpr[%d]; uint32_t cr_val = ((a < b) ? 8 : (a > b) ? 4 : 2); '
            'ctx->cr = (ctx->cr & ~(0xFu << %d)) | (cr_val << %d); }'
            % (t, c, r1, t, c, r2, shift(f), shift(f)))


def fcmp(fa, fb, f=7):
    return (I + '{ double a = ctx->fpr[%d]; double b = ctx->fpr[%d]; uint32_t cr_val = (a != a || b != b) ? 1 : '
            '(a < b) ? 8 : (a > b) ? 4 : 2; ctx->cr = (ctx->cr & ~(0xFu << %d)) | (cr_val << %d); }'
            % (fa, fb, shift(f), shift(f)))


def kbit(f, bit):
    return 28 - 4 * f + bit


def br(f, bit, target, neg=False):
    c = '((ctx->cr >> %d) & 1)' % kbit(f, bit)
    if neg:
        c = '(!%s)' % c
    return I + 'if (%s) goto %s;' % (c, target)


def br_ret(f, bit, neg=False):
    c = '((ctx->cr >> %d) & 1)' % kbit(f, bit)
    if neg:
        c = '(!%s)' % c
    return I + 'if (%s) return;' % c


def call(fn='func_00002000', lr=0x1234):
    return I + 'ctx->lr = 0x%08X; %s(ctx); DRAIN_TRAMPOLINE(ctx);' % (lr, fn)


def icall(lr=0x1234):
    return I + 'ctx->lr = 0x%08X; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);' % lr


def ptail(fn='func_00003000'):
    return I + '{ g_trampoline_fn = (void(*)(void*))%s; return; }' % fn


RET = I + 'return;'
FNHDR = 'void func_00001000(ppu_context* ctx) {'


def label(n):
    return 'loc_%08X:' % n


def loc(n):
    return 'loc_%08X' % n


def set_reg(r, expr='ctx->gpr[4] + ctx->gpr[5]'):
    return I + 'ctx->gpr[%d] = %s;' % (r, expr)


def opt(lines, exposed=()):
    return L.opt_cr(list(lines), frozenset(exposed))


def n_cmp(lines):
    return sum(1 for l in lines if 'cr_val' in l)


def n_raw_br(lines):
    return sum(1 for l in lines if re.search(r'\(ctx->cr >> \d+\) & 1\)', l))


# ---------------------------------------------------------------------------------------------------
# a tiny C-expression evaluator for the fused conditions (so that the tests check semantics, not text)
# ---------------------------------------------------------------------------------------------------

M64 = (1 << 64) - 1


def _cast(t, v):
    bits = int(re.search(r'(\d+)', t).group(1))
    v &= (1 << bits) - 1
    if not t.startswith('u') and v >= 1 << (bits - 1):
        v -= 1 << bits
    return v


_ATOM = re.compile(r'gpr\[\d+\]|_c\(.*?\)|-?0x[0-9A-Fa-f]+|-?\d+')


def _c_to_py(text):
    """Translate the lifter's C expressions (casts, !, ctx->gpr[]) to Python."""
    s = text.replace('ctx->gpr[', 'gpr[')
    s = re.sub(r'\b(0x[0-9A-Fa-f]+)u\b', r'\1', s)
    s = re.sub(r'(?<![\w\]])!(?!=)', ' not ', s)
    while True:
        ms = list(re.finditer(r'\((u?int\d+_t)\)', s))
        if not ms:
            return s
        m = ms[-1]                              # rightmost first: the operand is already translated
        j = m.end()
        if s[j] == '(':
            depth, k = 0, j
            while True:
                depth += (s[k] == '(') - (s[k] == ')')
                k += 1
                if depth == 0:
                    break
        else:
            k = _ATOM.match(s, j).end()
        s = s[:m.start()] + "_c('%s', %s)" % (m.group(1), s[j:k]) + s[k:]


def eval_c(text, gpr):
    return eval(_c_to_py(text), {'_c': _cast, 'gpr': gpr})


def reference_branch(cmp_line, br_line, gpr):
    """Reference semantics: run the compare into a zeroed CR, then test the branch's bit."""
    m = L.CMP_RE.match(cmp_line.strip())
    t, x, y, sh = m.group(1), m.group(2), m.group(3), int(m.group(4))
    a = eval_c('(%s)(%s)' % (t, x), gpr)
    b = eval_c('(%s)(%s)' % (t, y), gpr)
    cr_val = 8 if a < b else 4 if a > b else 2
    cr = (cr_val << sh) & 0xFFFFFFFF
    bm = re.search(r'\(ctx->cr >> (\d+)\) & 1\)', br_line)
    bit = (cr >> int(bm.group(1))) & 1
    return bool(bit) != ('(!((ctx->cr' in br_line)


EDGE = [0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
        0x100000000, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, M64, M64 - 1, 0x1FFFFFFFF]


# ---------------------------------------------------------------------------------------------------
# cr: fusion
# ---------------------------------------------------------------------------------------------------

class FusionTests(unittest.TestCase):

    def check_fused(self, cmp_line, f, bit, neg):
        b = br(f, bit, loc(0x2000), neg)
        body = [cmp_line, b, set_reg(9, 'ctx->gpr[9] + 1'), label(0x2000), RET]
        out = opt(body)
        # branch rewritten, compare dropped (CR0/1/5/6/7 are dead at the return)
        self.assertEqual(n_raw_br(out), 0, out)
        if f in (2, 3, 4):
            self.assertEqual(n_cmp(out), 1)
        else:
            self.assertEqual(n_cmp(out), 0, out)
        fused = [l for l in out if 'goto' in l][0]
        cond = re.match(r'^\s*if \((.*)\) goto loc_', fused).group(1)
        # semantics against the reference, over the operand edge cases
        for v1 in EDGE:
            for v2 in EDGE[::3]:
                gpr = [0] * 32
                gpr[3] = v1
                gpr[4] = v2
                self.assertEqual(eval_c(cond, gpr), reference_branch(cmp_line, b, gpr),
                                 (cmp_line, b, hex(v1), hex(v2), fused))
        return out

    def test_lt_gt_eq_and_negation_signed_immediate(self):
        for f in (7, 0, 1, 5, 6):
            for bit in (LT, GT, EQ):
                for neg in (False, True):
                    self.check_fused(cmp_imm(3, -1 if bit == LT else 5, f), f, bit, neg)

    def test_lt_gt_eq_and_negation_register_operands_all_widths(self):
        for signed in (True, False):
            for width in (32, 64):
                for bit in (LT, GT, EQ):
                    for neg in (False, True):
                        self.check_fused(cmp_reg(3, 4, 7, signed, width), 7, bit, neg)

    def test_unsigned_immediate(self):
        for bit in (LT, GT, EQ):
            self.check_fused(cmp_imm(3, 0x8000, 7, signed=False), 7, bit, False)

    def test_exact_text_signed_lt(self):
        out = opt([cmp_imm(3, 1, 7), br(7, LT, loc(0x2000)), label(0x2000), RET])
        self.assertIn(I + 'if (((int64_t)((int32_t)ctx->gpr[3]) < (int64_t)((int64_t)1))) goto loc_00002000;', out)

    def test_exact_text_negated_eq(self):
        out = opt([cmp_reg(3, 4, 6), br(6, EQ, loc(0x2000), neg=True), label(0x2000), RET])
        self.assertIn(I + 'if ((!((int64_t)((int32_t)ctx->gpr[3]) == (int64_t)((int32_t)ctx->gpr[4])))) goto loc_00002000;', out)

    def test_conditional_return_branch_is_fused(self):
        out = opt([cmp_imm(3, 0, 7), br_ret(7, EQ), call(), RET])
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)
        self.assertTrue(any(re.search(r'\) return;$', l) and 'int64_t' in l for l in out), out)

    def test_so_bit_is_never_fused(self):
        # the SO bit of the field was written by the compare's `| xer.so` term (not removed here)
        out = opt([cmp_imm(3, 0, 7), br(7, SO, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_two_branches_one_compare_both_fused(self):
        body = [cmp_imm(3, 0, 7), br(7, LT, loc(0x2000)), br(7, GT, loc(0x2004)),
                set_reg(9, '1'), label(0x2000), label(0x2004), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)

    def test_two_reaching_compares_not_fused(self):
        body = [cmp_imm(3, 0, 7), br(6, EQ, loc(0x2000)),   # (CR6 branch: reads the entry value, never fused)
                cmp_imm(4, 1, 7), label(0x2000),
                br(7, EQ, loc(0x2010)), set_reg(9, '1'), label(0x2010), RET]
        out = opt(body)
        # at loc_2000 CR7 comes from the first compare (via the goto) or the second (fallthrough)
        self.assertEqual(n_raw_br(out), 2)
        self.assertEqual(n_cmp(out), 2)

    def test_compare_on_one_path_only_not_fused(self):
        # via the goto CR7 still holds the caller's value, via the fallthrough it holds the compare
        body = [I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000), cmp_imm(3, 0, 7), label(0x2000),
                br(7, EQ, loc(0x2010)), set_reg(9, '1'), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_branch_on_entry_value_not_fused(self):
        out = opt([cmp_imm(3, 0, 7), br(6, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)

    def test_fcmp_stores_kept_branch_unfused(self):
        out = opt([fcmp(1, 2, 7), br(7, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_compare_with_call_operand_not_fused_not_dropped(self):
        line = (I + '{ uint64_t a = (uint64_t)ctx->gpr[0]; uint64_t b = des_skip_limit(0x6D); uint32_t cr_val = '
                '((a < b) ? 8 : (a > b) ? 4 : 2); ctx->cr = (ctx->cr & ~(0xFu << 28)) | (cr_val << 28); }')
        out = opt([line, br(0, LT, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(out[0], line)
        self.assertEqual(n_raw_br(out), 1)

    def test_compare_with_xer_so_term_still_matches(self):
        line = cmp_imm(3, 1, 7).replace('2); ctx->cr', '2) | ((ctx->xer >> 31) & 1u); ctx->cr')
        out = opt([line, br(7, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)

    def test_no_compare_returns_input_object(self):
        lines = [set_reg(3, '1'), RET]
        self.assertIs(L.opt_cr(lines, frozenset()), lines)

    def test_idempotent(self):
        body = [cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(9), label(0x2000), RET]
        once = opt(body)
        self.assertEqual(opt(once), once)


# ---------------------------------------------------------------------------------------------------
# cr: operand clobbers between compare and branch
# ---------------------------------------------------------------------------------------------------

ADDIC_DOT = (I + '{ uint64_t _a = ctx->gpr[3]; uint64_t _r = _a + (uint64_t)(int64_t)(-1); ctx->gpr[3] = _r; '
             'ctx->xer = (ctx->xer & ~(1u << 29)) | ((_r < _a) ? (1u << 29) : 0u); } '
             '{ int64_t _r = (int64_t)ctx->gpr[3]; uint32_t _c = (_r < 0) ? 8u : (_r > 0) ? 4u : 2u; '
             '_c |= (uint32_t)((ctx->xer >> 31) & 1u); ctx->cr = (ctx->cr & 0x0FFFFFFFu) | (_c << 28); }')
ADD_DOT = (I + 'ctx->gpr[3] = ctx->gpr[27] + ctx->gpr[0]; { int64_t _r = (int64_t)ctx->gpr[3]; '
           'uint32_t _c = (_r < 0) ? 8u : (_r > 0) ? 4u : 2u; _c |= (uint32_t)((ctx->xer >> 31) & 1u); '
           'ctx->cr = (ctx->cr & 0x0FFFFFFFu) | (_c << 28); }')
MFCR = I + 'ctx->gpr[3] = ctx->cr;'
MFOCRF = I + 'ctx->gpr[3] = ctx->cr & 0x1000000u;'


class OperandClobberTests(unittest.TestCase):

    def run_case(self, clobber, regs=(3,), expect_fused=False, store_stays=True):
        body = [cmp_imm(regs[0], 0, 7), clobber, br(7, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), RET]
        out = opt(body)
        if expect_fused:
            self.assertEqual(n_raw_br(out), 0, out)
        else:
            self.assertEqual(n_raw_br(out), 1, ('branch must not be fused', out))
            if store_stays:
                self.assertEqual(n_cmp(out), 1, ('compare store must stay', out))
        return out

    def test_control_unrelated_register_write_is_fused(self):
        self.run_case(set_reg(9, 'ctx->gpr[3] + 1'), expect_fused=True)

    def test_direct_write(self):
        self.run_case(set_reg(3, 'ctx->gpr[4] + ctx->gpr[5]'))

    def test_direct_compound_write(self):
        for op in ('+=', '-=', '|=', '&=', '^=', '<<=', '>>=', '*='):
            self.run_case(I + 'ctx->gpr[3] %s 1;' % op)

    def test_second_operand_register_write(self):
        body = [cmp_reg(3, 4, 7), set_reg(4, '0'), br(7, EQ, loc(0x2000)), label(0x2000), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_write_inside_call_line(self):
        # (CR7 is volatile: what the branch reads after a call is the callee's business, so the store may go;
        # what matters is that the branch is not fused to the stale operand)
        self.run_case(call(), store_stays=False)
        self.run_case(icall(), store_stays=False)
        self.run_case(I + 'lv2_syscall(ctx);', store_stays=False)
        # a non-volatile operand register (r31) is just as dead for the fusion: the call line is opaque
        body = [cmp_imm(31, 0, 7), call(), br(7, EQ, loc(0x2000)), label(0x2000), RET]
        self.assertEqual(n_raw_br(opt(body)), 1)

    def test_write_inside_conditional_else_call(self):
        # `else { call }` is not an unconditional call, but it can clobber everything
        self.run_case(I + 'else { ctx->lr = 0x00001234; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx); }',
                      store_stays=False)

    def test_addic_dot_writes_gpr_and_cr(self):
        self.run_case(ADDIC_DOT)

    def test_add_dot_writes_gpr_and_cr(self):
        self.run_case(ADD_DOT)

    def test_mfcr_writes_gpr(self):
        out = self.run_case(MFCR)
        self.assertEqual(n_cmp(out), 1)

    def test_mfocrf_writes_gpr(self):
        self.run_case(MFOCRF)

    def test_address_taken(self):
        self.run_case(I + 'ds_helper(&ctx->gpr[3], 4);')
        self.run_case(I + 'ds_helper(&ctx->gpr[7], 4);')      # any register: could be indexed from there

    def test_patch_hook_call_with_ctx(self):
        # des_*(ctx, ...) hooks may write any register through ctx
        self.run_case(I + 'des_pt_call(ctx, func_00123450, self, 1, 2);   /* PORT PATCH */')
        self.run_case(I + 'des_mouse_look_apply(ctx);   /* PORT PATCH */')

    def test_whole_context_restore(self):
        self.run_case(I + '*ctx = save;')
        self.run_case(I + '{ ppu_context save = *ctx; ctx->gpr[9] = 1; *ctx = save; }')

    def test_clobber_on_one_path_only(self):
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[9] == 0) goto %s;' % loc(0x2000),
                set_reg(3, '0'), label(0x2000), br(7, EQ, loc(0x2010)), set_reg(9, '1'), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_clobber_after_branch_is_harmless(self):
        out = opt([cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(3, '0'), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 0)

    def test_loop_back_edge_clobber(self):
        # compare before the loop; the loop body changes the operand before jumping back to the test
        body = [cmp_imm(3, 0, 7), label(0x2000), br(7, EQ, loc(0x2010)),
                set_reg(3, 'ctx->gpr[3] + 1'), I + 'goto %s;' % loc(0x2000), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_loop_back_edge_without_clobber_is_fused(self):
        body = [cmp_imm(3, 0, 7), label(0x2000), br(7, EQ, loc(0x2010)),
                set_reg(9, 'ctx->gpr[9] + 1'), I + 'goto %s;' % loc(0x2000), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)

    def test_compare_inside_loop_each_iteration(self):
        body = [label(0x2000), cmp_imm(3, 0, 7), br(7, EQ, loc(0x2010)),
                set_reg(3, 'ctx->gpr[3] - 1'), I + 'goto %s;' % loc(0x2000), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)


# ---------------------------------------------------------------------------------------------------
# cr: liveness of the CR store
# ---------------------------------------------------------------------------------------------------

class LivenessTests(unittest.TestCase):

    def test_cr2_to_cr4_live_at_return_keeps_store(self):
        for f in (2, 3, 4):
            out = opt([cmp_imm(3, 0, f), br(f, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), RET])
            self.assertEqual(n_raw_br(out), 0, 'branch is still fused')
            self.assertEqual(n_cmp(out), 1, 'CR%d is live at the return: store stays' % f)

    def test_cr2_to_cr4_live_at_conditional_return(self):
        out = opt([cmp_imm(3, 0, 3), br(3, EQ, loc(0x2000)), br_ret(7, EQ), label(0x2000), RET])
        self.assertEqual(n_cmp(out), 1)

    def test_volatile_fields_dead_at_return(self):
        for f in (0, 1, 5, 6, 7):
            out = opt([cmp_imm(3, 0, f), br(f, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), RET])
            self.assertEqual(n_cmp(out), 0, 'CR%d is dead at the return' % f)

    def test_volatile_field_dead_at_call_allows_drop(self):
        for f in (0, 1, 5, 7):
            out = opt([cmp_imm(3, 0, f), br(f, EQ, loc(0x2000)), call(), label(0x2000), RET])
            self.assertEqual(n_raw_br(out), 0)
            self.assertEqual(n_cmp(out), 0, 'CR%d is dead at a call to an ordinary function' % f)

    def test_volatile_field_read_after_a_call_is_the_callees(self):
        # a call ends the life of CR0/1/5/6/7 values (ABI: the callee may leave anything there): the compare
        # before the call is dead, and the branch after it is not fused to operands that were live across it
        for f in (0, 1, 5, 7):
            out = opt([cmp_imm(31, 0, f), call(), br(f, EQ, loc(0x2000)), label(0x2000), RET])
            self.assertEqual(n_raw_br(out), 1)
            self.assertEqual(n_cmp(out), 0)
        # CR2-4 survive a call, but the compare's operands do not (the call line is opaque): store kept
        out = opt([cmp_imm(31, 0, 3), call(), br(3, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_fused_conditional_return_keeps_nonvolatile_field_live(self):
        # the compare is overwritten on the fallthrough path: only the (fused) `if (cr bit) return;` keeps it live
        out = opt([cmp_imm(3, 0, 3), br_ret(3, EQ), cmp_imm(4, 1, 3), RET])
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 2)

    def test_conditional_return_with_plain_condition_sees_nonvolatile_fields(self):
        # the compare is overwritten on the fallthrough path: only the `if (...) return;` keeps it live
        out = opt([cmp_imm(3, 0, 3), I + 'if (ctx->gpr[9] == 0) return;', cmp_imm(4, 1, 3), RET])
        self.assertEqual(n_cmp(out), 2)
        out = opt([cmp_imm(3, 0, 7), I + 'if (ctx->gpr[9] == 0) return;', cmp_imm(4, 1, 7), RET])
        self.assertEqual(n_cmp(out), 0)

    def test_volatile_field_dead_at_indirect_call_and_syscall(self):
        for c in (icall(), I + 'lv2_syscall(ctx);'):
            out = opt([cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), c, label(0x2000), RET])
            self.assertEqual(n_cmp(out), 0)

    def test_cr6_is_live_at_a_call(self):
        # a varargs callee reads CR6 at entry
        out = opt([cmp_imm(3, 0, 6), br(6, EQ, loc(0x2000)), call(), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 1)

    def test_call_to_exposed_function_keeps_store(self):
        body = [cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000),
                call('func_00002000'), RET]
        self.assertEqual(n_cmp(opt(body, exposed={'func_00009999'})), 0)
        out = opt(body, exposed={'func_00002000'})
        self.assertEqual(n_raw_br(out), 0, 'the branch is still fused')
        self.assertEqual(n_cmp(out), 1, 'callee reads CR7 at entry: store stays')

    def test_call_to_exposed_function_without_drain_text_is_not_a_plain_call(self):
        body = [cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000),
                I + 'ctx->lr = 0x00001234; func_00002000(ctx);', RET]
        self.assertEqual(n_cmp(opt(body, exposed={'func_00002000'})), 1)

    def test_trampoline_tail_sees_all_fields(self):
        for f in (7, 0, 5):
            out = opt([cmp_imm(3, 0, f), br(f, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), ptail()])
            self.assertEqual(n_raw_br(out), 0)
            self.assertEqual(n_cmp(out), 1)

    def test_conditional_trampoline_tail_reads_cr_and_keeps_fallthrough(self):
        # real shape (3 sites in ppu_recomp_015.cpp): the condition is a raw CR bit test
        tail = I + 'if ((!((ctx->cr >> 5) & 1))) { g_trampoline_fn = (void(*)(void*))func_0002A1C0; return; }'
        out = opt([cmp_imm(3, 0, 6), tail, set_reg(9, '1'), RET])
        self.assertEqual(n_cmp(out), 1, 'the tail line reads CR6: store stays')
        # the fallthrough after the tail line still exists: a later raw read keeps an earlier store alive
        out = opt([cmp_imm(3, 0, 7), I + 'if ((!((ctx->cr >> 5) & 1))) { g_trampoline_fn = (void(*)(void*))'
                   'func_0002A1C0; return; }', MFCR, RET])
        self.assertEqual(n_cmp(out), 1)

    def test_conditional_trampoline_tail_ends_no_path_for_other_fields(self):
        tail = I + 'if (((ctx->cr >> 5) & 1)) { g_trampoline_fn = (void(*)(void*))func_0002A1C0; return; }'
        # a following compare+branch pair is reachable by fallthrough and fuses normally
        out = opt([tail, cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1, 'only the tail line keeps a raw CR test')
        self.assertEqual(n_cmp(out), 0)

    def test_conditional_return_block_keeps_fallthrough(self):
        # `if (...) { ...; return; }` returns only sometimes: the next line is still reached
        out = opt([cmp_imm(3, 0, 7), I + 'if (ctx->gpr[9] == 0) { ctx->gpr[3] = 0; return; }', MFCR, RET])
        self.assertEqual(n_cmp(out), 1)

    def join_case(self, middle):
        """cmp X reaches loc_B by the goto; the fallthrough goes through `middle` and then cmp Y. The branch at
        loc_B has two reaching compares and must stay a CR test (a lost fallthrough after `middle` would fuse
        it to X)."""
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000),
                middle, cmp_imm(4, 1, 7), label(0x2000), br(7, EQ, loc(0x2010)), set_reg(9, '1'),
                label(0x2010), RET]
        out = opt(body)
        joined = [l for l in out if 'goto loc_00002010' in l][0]
        self.assertIn('(ctx->cr >> 1) & 1', joined, (middle, out))
        self.assertEqual(n_cmp(out), 2, (middle, out))

    def test_fallthrough_kept_after_return_word_in_comment(self):
        self.join_case(I + 'ctx->gpr[9] = ctx->gpr[10];   /* return value */')
        self.join_case(I + 'ctx->gpr[9] = ctx->gpr[10];   // return value')
        self.join_case(I + '/* PORT PATCH: return early */')

    def test_fallthrough_kept_after_patch_lines(self):
        self.join_case(I + 'des_pt_apply_gate(ctx);   /* PORT PATCH: menu pointing (DES_POINT); returns at once */')
        self.join_case(I + 'ctx->gpr[3] = des_returns_one(ctx, 1);')
        self.join_case(I + 'ppu_mtfsb(ctx, 1, 2);')
        self.join_case(I + '{ uint64_t _v; memcpy(&_v, &ctx->fpr[1], 8); ppu_mtfsf(ctx, 0xFFu, (uint32_t)_v); }')

    def test_fallthrough_kept_after_conditional_return_blocks(self):
        self.join_case(I + 'if (ctx->gpr[9] == 0) { ctx->gpr[10] = 0; return; }')
        self.join_case(I + 'if (ctx->gpr[9] == 0) return;')
        self.join_case(I + 'if (!((ctx->cr >> 5) & 1)) { g_trampoline_fn = (void(*)(void*))func_0002A1C0; return; }')
        self.join_case(I + 'if (((ctx->cr >> 5) & 1)) { g_trampoline_fn = (void(*)(void*))func_0002A1C0; return; }')

    def test_fallthrough_kept_after_conditional_calls(self):
        self.join_case(I + 'else { ctx->lr = 0x00001234; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx); }')
        self.join_case(I + 'if (ctx->gpr[9]) { ctx->lr = 0x00001234; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx); }')
        self.join_case(I + 'ctx->lr = 0x1; { void* _sj = ds_sj_arm(ctx, __builtin_frame_address(0)); '
                       'if (!DS_SETJMP(*(jmp_buf*)_sj)) func_00002000(ctx); } DRAIN_TRAMPOLINE(ctx);')

    def test_conditional_else_call_keeps_store_for_later_read(self):
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[9] == 0) { ctx->gpr[10] = 1; }',
                I + 'else { ctx->lr = 0x00001234; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx); }', MFCR, RET]
        self.assertEqual(n_cmp(opt(body)), 1)

    def test_return_word_in_comment_does_not_hide_branch_fusion_state(self):
        # after a commented line the compare still reaches the branch
        out = opt([cmp_imm(3, 0, 7), I + 'ctx->gpr[9] = 1;   /* return value */', br(7, EQ, loc(0x2000)),
                   label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 0)

    def test_hook_call_is_not_an_abi_call(self):
        # a patch hook does not clobber volatile CR as a real call would: the compare must stay when a
        # later line reads the field, even across the hook
        out = opt([cmp_imm(3, 0, 7), I + 'des_mouse_look_apply(ctx);   /* PORT PATCH */', MFCR, RET])
        self.assertEqual(n_cmp(out), 1)
        out = opt([cmp_imm(3, 0, 6), I + 'ppu_mtfsf(ctx, 0xFFu, 0);', I + 'ctx->gpr[9] = ctx->cr;', RET])
        self.assertEqual(n_cmp(out), 1)
        out = opt([cmp_imm(3, 0, 7), I + 'ppu_context save = *ctx;', I + '*ctx = save;', MFCR, RET])
        self.assertEqual(n_cmp(out), 1)

    def test_label_with_trailing_text(self):
        # code on the label's own line is still code: here an mfcr that reads every field
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000), RET,
                'loc_00002000: ctx->gpr[9] = ctx->cr;', RET]
        self.assertEqual(n_cmp(opt(body)), 1, 'the mfcr on the label line reads the compare')

    def test_label_with_trailing_text_return_and_plain_code(self):
        # `loc_X: return;` is a return (CR7 dead); `loc_X: <plain code>` falls through
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000), RET,
                'loc_00002000: return;']
        self.assertEqual(n_cmp(opt(body)), 0)
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000), RET,
                'loc_00002000: ctx->gpr[9] = 1;', MFCR, RET]
        self.assertEqual(n_cmp(opt(body)), 1)

    def test_label_with_trailing_text_is_a_join_point(self):
        # the label line has code and the first compare reaches it by the goto, the second by fallthrough
        body = [cmp_imm(3, 0, 7), I + 'if (ctx->gpr[10] == 0) goto %s;' % loc(0x2000),
                cmp_imm(4, 1, 7), 'loc_00002000: ctx->gpr[9] = 1;', br(7, EQ, loc(0x2010)),
                label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1, out)    # the goto's condition is not a CR test
        self.assertEqual(n_cmp(out), 2)

    def test_label_with_trailing_comment(self):
        out = opt([cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(9, '1'),
                   'loc_00002000:   /* join */', RET])
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)

    def test_label_trailing_branch_is_a_branch(self):
        body = [cmp_imm(3, 0, 7), 'loc_00002000: ' + br(7, EQ, loc(0x2010)).strip(), set_reg(9, '1'),
                label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0, out)

    def test_unresolved_goto_target_has_all_fields_live(self):
        out = opt([cmp_imm(3, 0, 7), I + 'goto loc_0000F000;'])
        self.assertEqual(n_cmp(out), 1)
        out = opt([cmp_imm(3, 0, 7), I + 'if (ctx->gpr[9]) goto loc_0000F000;', RET])
        self.assertEqual(n_cmp(out), 1)

    def test_goto_edge_on_cr_reading_line(self):
        # the raw CR test with a goto must keep its edge: at loc_2000 CR7 comes from the first compare
        # (via the goto) or the second one (fallthrough), so the branch there can not be fused
        body = [cmp_imm(3, 0, 7),
                I + 'if ((ctx->cr & 0x2u) && ctx->gpr[9]) goto %s;' % loc(0x2000),
                cmp_imm(4, 1, 7),
                label(0x2000), br(7, EQ, loc(0x2010)), set_reg(9, '1'), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1, out)
        self.assertEqual(n_cmp(out), 2)

    def test_goto_edge_on_cr_reading_line_target_only_reachable_by_it(self):
        body = [cmp_imm(3, 0, 7),
                I + 'if ((ctx->cr & 0x2u) && ctx->gpr[9]) goto %s;' % loc(0x2000), RET,
                label(0x2000), br(7, EQ, loc(0x2010)), label(0x2010), RET]
        out = opt(body)
        self.assertEqual(n_cmp(out), 1)           # the raw test reads CR7

    def test_cr_reading_line_with_goto_and_return(self):
        out = opt([cmp_imm(3, 0, 7), I + 'if ((ctx->cr & 0x2u)) { ctx->gpr[3] = 1; return; }', RET])
        self.assertEqual(n_cmp(out), 1)

    def test_switch_sees_all_fields(self):
        sw = (I + 'switch ((uint32_t)ctx->ctr) { case 0x00002000u: goto loc_00002000; default: ps3_indirect_call(ctx); '
              'return; } return;')
        out = opt([cmp_imm(3, 0, 7), sw, label(0x2000), RET])
        self.assertEqual(n_cmp(out), 1)

    def test_import_stub_hle_call_return_line(self):
        line = I + 'ps3_hle_call(0x99D397ACu, ctx); return;  /* import stub */'
        out = opt([cmp_imm(3, 0, 3), line])
        self.assertEqual(n_cmp(out), 1)

    def test_vector_compare_write_kills_field(self):
        vcmp = I + '{ uint32_t _c6 = vmx_vcmpeqfp(&ctx->vr[0], &ctx->vr[0], &ctx->vr[1]); ctx->cr = (ctx->cr & ~0xF0u) | (_c6 << 4); }'
        # CR6 is rewritten: the earlier compare into CR6 is dead
        out = opt([cmp_imm(3, 0, 6), vcmp, RET])
        self.assertEqual(n_cmp(out), 0)

    def test_single_bit_cr_logic_forgets_everything(self):
        crop = (I + '{ uint32_t a = (ctx->cr >> (31 - 28)) & 1; uint32_t b = (ctx->cr >> (31 - 30)) & 1; '
                'ctx->cr = (ctx->cr & ~(1u << (31 - 30))) | ((a | b) << (31 - 30)); }')
        out = opt([cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000), crop, br(7, GT, loc(0x2010)),
                   label(0x2010), RET])
        # CR7 EQ/GT read by the logic op and by the second branch (whose def is no longer a plain compare)
        self.assertEqual(n_cmp(out), 1)

    def test_compare_overwritten_before_use_is_dead(self):
        out = opt([cmp_imm(3, 0, 7), cmp_imm(4, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_cmp(out), 0)
        self.assertIn('ctx->gpr[4]', [l for l in out if 'goto' in l][0])

    def test_70_plus_compares_in_one_function(self):
        body = []
        n = 75
        for i in range(n):
            body.append(cmp_imm(14 + i % 10, i, 7))
            body.append(br(7, EQ, loc(0x3000 + 4 * i)))
        for i in range(n):
            body.append(label(0x3000 + 4 * i))
        body.append(RET)
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0)
        self.assertEqual(n_cmp(out), 0)
        # compare #70 (id > 64) with the operand clobbered before its branch
        body = [cmp_imm(14 + i % 10, i, 7) for i in range(70)]
        body.append(set_reg(14 + 69 % 10, '0'))
        body += [br(7, EQ, loc(0x3000)), label(0x3000), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 1, 'the clobbered operand of compare #70 blocks the fusion')
        self.assertEqual(n_cmp(out), 1)
        # the same without the clobber: fused with the 70th compare, the first 69 are dead
        body = [cmp_imm(14 + i % 10, i, 7) for i in range(70)]
        body += [br(7, EQ, loc(0x3000)), label(0x3000), RET]
        out = opt(body)
        self.assertEqual(n_raw_br(out), 0)
        cond = [l for l in out if 'goto' in l][0]
        self.assertIn('ctx->gpr[%d]' % (14 + 69 % 10), cond)
        self.assertIn('== (int64_t)((int64_t)69)', cond)
        # clobbering an operand of one of the first 69 compares must not block the fusion
        body = [cmp_imm(14 + i % 10, i, 7) for i in range(69)] + [cmp_imm(30, 7, 7), set_reg(14, '0'),
                                                                   br(7, EQ, loc(0x3000)), label(0x3000), RET]
        self.assertEqual(n_raw_br(opt(body)), 0)

    def test_function_text_end_to_end(self):
        text = '\n'.join([FNHDR, I + 'PPU_MM_SNAP', cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)),
                          set_reg(9, '1'), label(0x2000), RET, '}', ''])
        out = L.opt_body(text, {'cr'}, frozenset())
        self.assertIn('if (((int64_t)((int32_t)ctx->gpr[3]) == (int64_t)((int64_t)0))) goto loc_00002000;', out)
        self.assertNotIn('cr_val', out)
        self.assertTrue(out.startswith(FNHDR))
        self.assertTrue(out.endswith('}\n'))


# ---------------------------------------------------------------------------------------------------
# latent defects: shapes the lifter does not emit today (checked against the whole port/recompiled corpus:
# every CR write there is nibble-aligned, one write per line, no `&ctx->gpr`, no computed gpr index, no goto to
# a label outside its function), where opt_cr's model is unsound. Each test is an expected failure until the
# fix named in its comment is applied to tools/lift_opt.py; then remove the decorator.
# ---------------------------------------------------------------------------------------------------

class LatentDefectTests(unittest.TestCase):

    # DEFECT: for a `br` node whose target label is not in the function, the successor pass sets
    # nd.uses |= ALLF but the liveness pass then recomputes u for every 'br' node as `0 if fused else 1 << f`,
    # losing the exit's use: the compare feeding a CR branch that leaves the function is dropped although the
    # exit sees every field. (goto / cgoto / complex nodes with an unresolved target are right.)
    # FIX (opt_cr, liveness loop, after `if not nd.target: u |= NONVOL`):
    #     elif nd.target not in label_at: u |= ALLF
    def test_unresolved_goto_target_on_a_cr_branch(self):
        out = opt([cmp_imm(3, 0, 7), br(7, EQ, 'loc_0000F000'), RET])
        self.assertEqual(n_cmp(out), 1)

    # DEFECT: _cr_other models a write `ctx->cr = (ctx->cr & MASK) | ...` as killing the fields whose nibble in
    # MASK is 0. A nibble that is neither 0 nor 0xF (a misaligned `~(0xFu << 2)`, a single-bit mask such as
    # 0xF7FFFFFFu) is a read-modify-write of that field; it is neither a kill nor a use, so the earlier compare
    # stays the unique reaching definition of the field (wrong fusion) and looks dead (wrong drop).
    # FIX (_cr_other, after computing `mask`): if any nibble of mask is not in (0, 0xF): return 0, ALLF, True
    def test_partial_nibble_cr_write_ends_the_compare(self):
        part = I + 'ctx->cr = (ctx->cr & 0xF7FFFFFFu) | ((uint32_t)ctx->gpr[9] & 0x08000000u);'
        out = opt([cmp_imm(3, 0, 0), part, br(0, GT, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_misaligned_cr_write_ends_the_compare(self):
        mis = I + 'ctx->cr = (ctx->cr & ~(0xFu << 2)) | (ctx->gpr[9] << 2);'
        out = opt([cmp_imm(3, 0, 7), mis, br(7, GT, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1)

    # DEFECT: a line with two CR writes: _cr_other removes only the first header, reports `weird` False and the
    # kills of the first write only.
    # FIX (_cr_other, at `if 'ctx->cr' in rest2:`): set weird = True when rest2 still contains a `ctx->cr =` /
    # `|=` / `&=` / `^=` write.
    def test_two_cr_writes_on_one_line(self):
        two = (I + '{ uint32_t f = (ctx->cr >> 28) & 0xF; ctx->cr = (ctx->cr & 0x0FFFFFFFu) | (f << 28); '
               'ctx->cr = (ctx->cr & ~(0xFu << 0)) | (f << 0); }')
        out = opt([cmp_imm(3, 0, 7), two, br(7, EQ, loc(0x2000)), label(0x2000), RET])
        self.assertEqual(n_raw_br(out), 1, 'CR7 was rewritten by the second statement')

    # DEFECT: a conditional goto / return whose condition takes the address of a register (`&ctx->gpr[3]`) or
    # indexes the register file with a computed index is classified 'cgoto' / 'cret' (or not at all), whose
    # only register writes are the literal `ctx->gpr[N] =` forms.
    # FIX: a shared OPAQUE_GPR_RE = r'&ctx->gpr|ctx->gpr\[(?!\d+\])|ctx->gpr(?!\[)' that sends such a line to
    # the 'complex' node (add `and not OPAQUE_GPR_RE.search(s)` to the COND_GOTO_RE / COND_RET_RE tests and
    # `or OPAQUE_GPR_RE.search(s)` to the final catch-all).
    def test_address_taken_in_conditional_goto(self):
        out = opt([cmp_imm(3, 0, 7), I + 'if (ds_helper(&ctx->gpr[3])) goto loc_00002000;', br(7, EQ, loc(0x2010)),
                   label(0x2000), label(0x2010), RET])
        self.assertEqual(n_raw_br(out), 1)

    def test_address_taken_in_conditional_return(self):
        out = opt([cmp_imm(3, 0, 7), I + 'if (ds_helper(&ctx->gpr[3])) return;', br(7, EQ, loc(0x2010)),
                   label(0x2010), RET])
        self.assertEqual(n_raw_br(out), 1)

    # DEFECT: a function body that ends without `return;` / a tail / a goto falls off the end of the C++ function,
    # which returns with CR2-4 live, but opt_cr gives its last node no use at all (the lifter always ends functions
    # with a terminator today).
    # FIX (opt_cr, liveness setup): `if i == n - 1 and nd.kind not in ('ret', 'ptail', 'goto', 'switch'): u |= NONVOL`
    def test_falling_off_the_end_returns_with_nonvolatile_fields_live(self):
        out = opt([cmp_imm(3, 0, 3), set_reg(9, '1')])
        self.assertEqual(n_cmp(out), 1)

    def test_computed_register_index_write(self):
        out = opt([cmp_imm(3, 0, 7), I + 'ctx->gpr[ctx->ctr & 31] = 1;', br(7, EQ, loc(0x2010)), label(0x2010), RET])
        self.assertEqual(n_raw_br(out), 1)


# ---------------------------------------------------------------------------------------------------
# the synthetic functions of the differential harness (func_0FFF0001..5), verbatim lifter shapes
# ---------------------------------------------------------------------------------------------------

def _soc(reg, imm, shift_):
    return (I + '{ int64_t a = (int32_t)ctx->gpr[%d]; int64_t b = (int64_t)%d; uint32_t cr_val = ((a < b) ? 8 : (a > b) ? 4 : 2) '
            '| ((ctx->xer >> 31) & 1u); ctx->cr = (ctx->cr & ~(0xFu << %d)) | (cr_val << %d); }' % (reg, imm, shift_, shift_))


SYN_TAIL = [I + 'ctx->gpr[3] = (int64_t)(int32_t)(1);', I + 'vm_write32(ctx->gpr[1] + 0x10, ctx->gpr[3]);', RET,
            'loc_00000100:', I + 'ctx->gpr[3] = (int64_t)(int32_t)(2);', I + 'vm_write32(ctx->gpr[1] + 0x10, ctx->gpr[3]);', RET]


class HarnessSyntheticTests(unittest.TestCase):
    """Bodies of func_0FFF0001..0005 of scratchpad difftest/synth.pkl, run through opt_chunk with the SO term in
    place. Each used to be mis-optimised by an earlier version of the pass; the differential harness agrees with
    the expectations below (original and optimised outputs identical over thousands of random states)."""

    def run_fn(self, body, exposed=()):
        text = '\n'.join(['void func_0FFF0001(ppu_context* ctx) {', I + 'PPU_MM_SNAP'] + body + ['}', ''])
        out = L.opt_chunk(text, {'cr'}, frozenset(exposed)).split('\n')
        return out[2:-2]

    def test_0001_addic_dot_between_compare_and_branch(self):
        addic = ADDIC_DOT.replace('gpr[3]', 'gpr[10]')
        out = self.run_fn([_soc(10, 0, 24), addic, I + 'if (((ctx->cr >> 25) & 1)) goto loc_00000100;'] + SYN_TAIL)
        self.assertEqual(n_raw_br(out), 1, 'r10 was rewritten by addic.: the branch must still test CR1')
        self.assertEqual(n_cmp(out), 1, 'and the CR1 store must stay')

    def test_0002_add_dot_between_compare_and_branch(self):
        add = (I + 'ctx->gpr[10] = ctx->gpr[10] + ctx->gpr[4]; { int64_t _r = (int64_t)ctx->gpr[10]; uint32_t _c = '
               '(_r < 0) ? 8u : (_r > 0) ? 4u : 2u; _c |= (uint32_t)((ctx->xer >> 31) & 1u); ctx->cr = (ctx->cr & '
               '0x0FFFFFFFu) | (_c << 28); }')
        out = self.run_fn([_soc(10, 0, 24), add, I + 'if (((ctx->cr >> 25) & 1)) goto loc_00000100;'] + SYN_TAIL)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1)

    def test_0003_mfcr_between_compare_and_branch(self):
        out = self.run_fn([_soc(10, 0, 24), I + 'ctx->gpr[10] = ctx->cr;', I + 'vm_write32(ctx->gpr[1] + 0x20, ctx->gpr[10]);',
                           I + 'if (((ctx->cr >> 25) & 1)) goto loc_00000100;'] + SYN_TAIL)
        self.assertEqual(n_raw_br(out), 1)
        self.assertEqual(n_cmp(out), 1, 'mfcr reads the compare result and clobbers the operand')

    def test_0004_else_call_is_conditional(self):
        out = self.run_fn([_soc(3, 5, 28), I + 'if ((uint32_t)ctx->gpr[5] == 0u) ctx->gpr[6] = 1;',
                           I + 'else { ctx->lr = 0x00000200; func_00000900(ctx); DRAIN_TRAMPOLINE(ctx); }',
                           I + 'if (((ctx->cr >> 29) & 1)) goto loc_00000100;'] + SYN_TAIL)
        self.assertEqual(n_raw_br(out), 1, 'r3 is clobbered on the else path: no fusion')
        self.assertEqual(n_cmp(out), 1, 'and the then-path still reads the compare')

    def test_0005_cr_test_with_extra_condition_and_two_defs(self):
        body = [_soc(3, 5, 28),
                I + 'if ((!((ctx->cr >> 29) & 1)) || br_on()) goto loc_00000100;',
                _soc(4, 9, 28),
                I + 'if (((ctx->cr >> 29) & 1)) goto loc_00000100;',
                I + 'ctx->gpr[3] = (int64_t)(int32_t)(1);', I + 'vm_write32(ctx->gpr[1] + 0x10, ctx->gpr[3]);', RET,
                'loc_00000100:',
                I + 'if (((ctx->cr >> 29) & 1)) goto loc_00000200;',
                I + 'ctx->gpr[3] = (int64_t)(int32_t)(2);', I + 'vm_write32(ctx->gpr[1] + 0x10, ctx->gpr[3]);', RET,
                'loc_00000200:', I + 'ctx->gpr[3] = (int64_t)(int32_t)(3);',
                I + 'vm_write32(ctx->gpr[1] + 0x10, ctx->gpr[3]);', RET]
        out = self.run_fn(body)
        # the second compare feeds the next branch directly and is also read at loc_00000100: fused, store kept
        fused = [l for l in out if 'goto loc_00000100' in l and 'int64_t' in l]
        self.assertEqual(len(fused), 1)
        self.assertIn('ctx->gpr[4]', fused[0])
        self.assertEqual(n_cmp(out), 2)
        # loc_00000100 is reached with CR0 from the first compare (goto on line 2) or the second one
        at_join = [l for l in out if 'goto loc_00000200' in l][0]
        self.assertIn('(ctx->cr >> 29) & 1', at_join)


# ---------------------------------------------------------------------------------------------------
# cs: dead callee-saved register saves
# ---------------------------------------------------------------------------------------------------

def vmw(off, reg):
    return I + 'vm_write64(ctx->gpr[1] + %s, ctx->gpr[%d]);' % (('-0x%X' % -off) if off < 0 else ('0x%X' % off), reg)


def cs_func(frame=0xE0, regs=(26, 27, 28, 29, 31), middle=None, prologue_extra=(), restore=None, epilogue=None):
    """A real-shaped frame: _cs_ copies, stdu, the register saves, `middle`, restores, epilogue, return."""
    lines = [I + 'PPU_MM_SNAP']
    for r in regs:
        lines.append(I + 'uint64_t _cs_%d = ctx->gpr[%d];' % (r, r))
    lines.append(I + 'vm_write64(ctx->gpr[1] + -0x%X, ctx->gpr[1]); ctx->gpr[1] += -0x%X;' % (frame, frame))
    lines.append(I + 'ctx->gpr[0] = ctx->lr;')
    lines += list(prologue_extra)
    for r in regs:
        lines.append(vmw(frame - 8 * (32 - r), r))
    lines += list(middle or [])
    for r in (regs if restore is None else restore):
        lines.append(I + 'ctx->gpr[%d] = _cs_%d;' % (r, r))
    lines.append(epilogue or (I + 'ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0x%X);' % frame))
    lines.append(RET)
    return lines


def saves_left(lines):
    return [l for l in lines if L.CS_SAVE_RE.match(l)]


class CsTests(unittest.TestCase):

    def test_drops_exactly_the_register_saves(self):
        body = cs_func()
        out = L.opt_cs(list(body))
        self.assertEqual(saves_left(out), [])
        self.assertEqual(len(out), len(body) - 5)
        # nothing else changed: the stdu line, the restores and the epilogue are untouched
        for l in body:
            if not L.CS_SAVE_RE.match(l):
                self.assertIn(l, out)
        self.assertTrue(any('+= -0xE0' in l for l in out))

    def test_slot_formula(self):
        # r14 is at frame - 8*18, r31 at frame - 8
        for frame, reg in ((0x90, 14), (0x90, 31), (0x120, 20)):
            body = cs_func(frame=frame, regs=(reg,))
            self.assertEqual(saves_left(L.opt_cs(list(body))), [])

    def test_wrong_slot_for_register_is_kept(self):
        # r31's value stored in r28's slot, r26's in r31's slot: not a register save of this frame
        body = cs_func(regs=(26, 31), prologue_extra=[])
        body.insert(body.index([l for l in body if 'vm_write64(ctx->gpr[1] + 0xD8, ctx->gpr[31])' in l][0]),
                    vmw(0xC0, 31))
        out = L.opt_cs(list(body))
        self.assertIn(vmw(0xC0, 31), out)
        self.assertEqual(len(saves_left(out)), 1)

    def test_keeps_outgoing_stack_argument_stores_func_0102ECF0_shape(self):
        # func_0102ECF0: after the first branch, r31 (zero) is stored to 0x70..0x90 as call arguments
        # for func_010BCED8; the slots of r26..r31 are 0xB0, 0xB8, 0xC0, 0xC8, 0xD8
        middle = [I + 'ctx->gpr[31] = (int64_t)(int32_t)(0);',
                  I + 'if (ctx->gpr[3] == 0) goto loc_0102ED50;',
                  label(0x102ED28), I + 'return;',
                  label(0x102ED50)] + [vmw(o, 31) for o in (0x90, 0x70, 0x78, 0x80, 0x88)] + [
                  I + 'ctx->lr = 0x0102EDC8; func_010BCED8(ctx); DRAIN_TRAMPOLINE(ctx);']
        body = cs_func(middle=middle)
        out = L.opt_cs(list(body))
        for o in (0x90, 0x70, 0x78, 0x80, 0x88):
            self.assertIn(vmw(o, 31), out)
        self.assertEqual(saves_left(out).count(vmw(0xD8, 31)), 0)
        # and an argument store that happens to hit a register slot with the right register, but after
        # the first label, is also an argument store
        # (the later mention of the slot also keeps the real prologue save: two stores remain)
        middle2 = [label(0x2000), vmw(0xD8, 31), I + 'ctx->lr = 0x1; func_010BCED8(ctx); DRAIN_TRAMPOLINE(ctx);']
        out = L.opt_cs(cs_func(middle=middle2))
        self.assertEqual(out.count(vmw(0xD8, 31)), 2)
        self.assertNotIn(vmw(0xB0, 26), out)

    def test_store_after_first_call_is_kept(self):
        body = cs_func(regs=(31,))
        # move the (only) save after a call
        i = body.index(vmw(0xD8, 31))
        del body[i]
        body.insert(i, I + 'ctx->lr = 0x1; func_00002000(ctx); DRAIN_TRAMPOLINE(ctx);')
        body.insert(i + 1, vmw(0xD8, 31))
        out = L.opt_cs(list(body))
        self.assertIn(vmw(0xD8, 31), out)

    def test_store_after_label_is_kept(self):
        body = cs_func(regs=(31,))
        i = body.index(vmw(0xD8, 31))
        del body[i]
        body[i:i] = [label(0x2000), vmw(0xD8, 31)]
        self.assertIn(vmw(0xD8, 31), L.opt_cs(list(body)))

    def test_store_after_conditional_branch_is_kept(self):
        body = cs_func(regs=(31,))
        i = body.index(vmw(0xD8, 31))
        del body[i]
        body[i:i] = [I + 'if (ctx->gpr[3] == 0) goto loc_00002000;', vmw(0xD8, 31), label(0x2000)]
        self.assertIn(vmw(0xD8, 31), L.opt_cs(list(body)))

    def test_store_after_return_or_goto_is_kept(self):
        for stop in (I + 'return;', I + 'goto loc_00002000;', I + 'switch ((uint32_t)ctx->ctr) { default: return; }',
                     ptail()):
            body = cs_func(regs=(31,))
            i = body.index(vmw(0xD8, 31))
            del body[i]
            body[i:i] = [stop, vmw(0xD8, 31), label(0x2000)]
            # (the tail forms bail out earlier; either way the store survives)
            self.assertIn(vmw(0xD8, 31), L.opt_cs(list(body)), stop)

    def test_slot_mentioned_elsewhere_keeps_the_save(self):
        for other in (I + 'ctx->gpr[7] = vm_read64(ctx->gpr[1] + 0xC8);',                 # read the slot
                      I + 'ctx->gpr[7] = vm_read32(ctx->gpr[1] + 0xCC);',                 # partial overlap, low half
                      I + 'ctx->gpr[7] = vm_read32(ctx->gpr[1] + 0xC4);',                 # partial overlap
                      I + 'vm_write32(ctx->gpr[1] + 0xC8, ctx->gpr[7]);',                 # overwrite
                      I + 'ctx->gpr[7] = ctx->gpr[1] + (int64_t)(0xC8);',                 # address taken
                      I + 'ctx->gpr[7] = ctx->gpr[1] + (int64_t)(0xC0);'):                # neighbour slot's address
            body = cs_func(regs=(29,), middle=[other])
            out = L.opt_cs(list(body))
            if other.endswith('(0xC0);'):
                # 0xC0 is 8 bytes below 0xC8: the object at 0xC0 ends where the slot begins
                self.assertEqual(saves_left(out), [], other)
            else:
                self.assertEqual(saves_left(out), [vmw(0xC8, 29)], other)

    def test_other_slots_do_not_keep_the_save(self):
        body = cs_func(regs=(29,), middle=[I + 'ctx->gpr[7] = vm_read64(ctx->gpr[1] + 0x70);',
                                           vmw(0x90, 3)])
        self.assertEqual([l for l in L.opt_cs(list(body)) if '0xC8' in l], [])
        self.assertIn(vmw(0x90, 3), L.opt_cs(list(body)))

    def test_trampoline_tail_keeps_everything(self):
        body = cs_func(middle=[ptail()])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)
        body = cs_func(middle=[I + 'if (ctx->gpr[3]) { g_trampoline_fn = (void(*)(void*))func_00003000; return; }'])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)

    def test_indirect_call_keeps_everything(self):
        body = cs_func(middle=[icall()])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)
        body = cs_func(middle=[I + 'switch ((uint32_t)ctx->ctr) { case 0x00002000u: goto loc_00002000; default: '
                               'ps3_indirect_call(ctx); return; } return;', label(0x2000)])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)

    def test_r1_modified_twice_keeps_everything(self):
        body = cs_func(middle=[I + 'vm_write64(ctx->gpr[1] + -0x40, ctx->gpr[1]); ctx->gpr[1] += -0x40;'])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)
        body = cs_func(middle=[I + 'ctx->gpr[1] = ctx->gpr[5];'])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)
        body = cs_func(middle=[I + 'ctx->gpr[1] -= 0x10;'])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)

    def test_second_stdu_of_the_same_size_keeps_everything(self):
        # a second frame allocation of the same size leaves `frame` unchanged: only the count catches it
        body = cs_func(middle=[I + 'vm_write64(ctx->gpr[1] + -0xE0, ctx->gpr[1]); ctx->gpr[1] += -0xE0;'])
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)

    def test_epilogue_with_a_different_frame_keeps_everything(self):
        body = cs_func(epilogue=I + 'ctx->gpr[1] = ctx->gpr[1] + (int64_t)(0xF0);')
        self.assertEqual(len(saves_left(L.opt_cs(list(body)))), 5)

    def test_save_without_restore_through_cs_copy_is_kept(self):
        body = cs_func(restore=[26, 27, 28, 29])     # r31 is not restored from _cs_31
        out = L.opt_cs(list(body))
        self.assertEqual(saves_left(out), [vmw(0xD8, 31)])

    def test_save_of_register_without_cs_copy_is_kept(self):
        body = cs_func(regs=(26, 31))
        i = body.index(vmw(0xB0, 26))
        body.insert(i, vmw(0xC8, 29))            # r29 has no `_cs_29` declaration
        out = L.opt_cs(list(body))
        self.assertIn(vmw(0xC8, 29), out)
        self.assertNotIn(vmw(0xB0, 26), out)

    def test_no_cs_declarations_no_change(self):
        body = [vmw(0xD8, 31), RET]
        self.assertIs(L.opt_cs(body), body)

    def test_non_callee_saved_register_is_never_dropped(self):
        body = cs_func(regs=(31,))
        body.insert(body.index(vmw(0xD8, 31)), vmw(0xE0 - 8 * 20, 12))
        out = L.opt_cs(list(body))
        self.assertIn(vmw(0xE0 - 8 * 20, 12), out)

    def test_frameless_function_red_zone_save(self):
        # no stdu: frame is 0, the slot is r1 - 8*(32-N) (the PowerPC red zone); the formula still holds
        body = [I + 'uint64_t _cs_31 = ctx->gpr[31];', vmw(-8, 31), I + 'ctx->gpr[31] = _cs_31;', RET]
        self.assertEqual(saves_left(L.opt_cs(list(body))), [])
        # ... but not when the slot is anything else
        body = [I + 'uint64_t _cs_31 = ctx->gpr[31];', vmw(-16, 31), I + 'ctx->gpr[31] = _cs_31;', RET]
        self.assertEqual(saves_left(L.opt_cs(list(body))), [vmw(-16, 31)])

    def test_chunk_level_cs_only(self):
        text = '\n'.join([FNHDR] + cs_func() + ['}', ''])
        out = L.opt_chunk(text, {'cs'})
        self.assertEqual(len([l for l in out.split('\n') if L.CS_SAVE_RE.match(l)]), 0)
        out = L.opt_chunk(text, {'so'})
        self.assertEqual(len([l for l in out.split('\n') if L.CS_SAVE_RE.match(l)]), 5)


# ---------------------------------------------------------------------------------------------------
# exposed functions
# ---------------------------------------------------------------------------------------------------

class ExposedTests(unittest.TestCase):

    def exposed(self, *bodies):
        text = ''
        for n, b in enumerate(bodies):
            text += 'void func_%08X(ppu_context* ctx) {\n%s\n}\n' % (0x1000 + 0x10 * n, '\n'.join(b))
        return L.find_exposed(text)

    def test_reads_volatile_field_first(self):
        self.assertEqual(self.exposed([br(7, EQ, loc(0x2000)), label(0x2000), RET]), {'func_00001000'})
        self.assertEqual(self.exposed([br(1, GT, loc(0x2000)), label(0x2000), RET]), {'func_00001000'})

    def test_compare_first_is_not_exposed(self):
        self.assertEqual(self.exposed([cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000), RET]), set())

    def test_nonvolatile_field_read_is_not_exposed(self):
        self.assertEqual(self.exposed([br(3, EQ, loc(0x2000)), label(0x2000), RET]), set())

    def test_mfcr_first_is_exposed(self):
        self.assertEqual(self.exposed([MFCR, RET]), {'func_00001000'})


# ---------------------------------------------------------------------------------------------------
# so / drain text transforms, memory-model header
# ---------------------------------------------------------------------------------------------------

DRAIN_PLAIN = '''/* Drain pending trampolines after any call that might set g_trampoline_fn.
 * Converts cross-fragment fallthrough chains into iterative loops. */
#define DRAIN_TRAMPOLINE(ctx) do { \\
    while (g_trampoline_fn) { \\
        void(*_tf)(void*) = g_trampoline_fn; \\
        g_trampoline_fn = 0; \\
        _tf((void*)(ctx)); \\
    } \\
} while(0)
'''

# the macro as ppu_recomp_015.cpp has it (lines ~246-253): with the patched-in TOC register check
DRAIN_TOC = '''/* Drain pending trampolines after any call that might set g_trampoline_fn.
 * Converts cross-fragment fallthrough chains into iterative loops. */
extern "C" void ds_toc_check(void*);
#define DRAIN_TRAMPOLINE(ctx) do { \\
    while (g_trampoline_fn) { \\
        void(*_tf)(void*) = g_trampoline_fn; \\
        g_trampoline_fn = 0; \\
        _tf((void*)(ctx)); \\
    } \\
    { const uint32_t _toc_r2 = (uint32_t)((ppu_context*)(ctx))->gpr[2]; if (_toc_r2 != 0x019B5040u && _toc_r2 != 0x019D3BACu && _toc_r2 != 0x019C448Cu) ds_toc_check((void*)(ctx)); } \\
} while(0)
'''


def real_drain_macro():
    p = os.path.join(RECOMP, 'ppu_recomp_015.cpp')
    if not os.path.exists(p):
        return None
    head = L.read_lifted(p)[:64 * 1024]
    m = L.DRAIN_RE.search(head)
    return m.group(0) if m else None


class TextTransformTests(unittest.TestCase):

    def test_drain_with_toc_check(self):
        text = 'before\n' + DRAIN_TOC + 'after\n'
        out = L.opt_chunk(text, {'drain'})
        self.assertIn('extern "C" void ppu_drain_slow(void*);', out)
        self.assertIn('#ifdef DS_TOC_CHECK', out)
        self.assertEqual(out.count('#define DRAIN_TRAMPOLINE(ctx)'), 2)    # one per #ifdef branch
        self.assertEqual(out.count('ppu_drain_slow((void*)(ctx))'), 2)
        self.assertNotIn('while (g_trampoline_fn)', out)
        # the TOC check survives only under DS_TOC_CHECK
        head, _, tail = out.partition('#else')
        self.assertIn('_toc_r2', head)
        self.assertNotIn('_toc_r2', tail)
        self.assertTrue(out.startswith('before\n'))
        self.assertTrue(out.endswith('after\n'))

    def test_drain_without_toc_check(self):
        out = L.opt_chunk(DRAIN_PLAIN, {'drain'})
        self.assertIn('ppu_drain_slow', out)
        self.assertNotIn('_toc_r2', out)
        self.assertNotIn('while (g_trampoline_fn)', out)

    def test_drain_real_macro_text(self):
        macro = real_drain_macro()
        if macro is None:
            self.skipTest('port/recompiled/ppu_recomp_015.cpp not present')
        out = L.opt_chunk('#include "ppu_recomp.h"\n' + macro + '\nvoid x();\n', {'drain'})
        self.assertIn('ppu_drain_slow', out)
        self.assertNotIn('while (g_trampoline_fn)', out)

    def test_drain_unknown_macro_shape_is_an_error(self):
        with self.assertRaises(SystemExit):
            L.opt_chunk('#define DRAIN_TRAMPOLINE(ctx) do { x(); } while(0)\n', {'drain'})

    def test_drain_not_present_is_fine(self):
        self.assertEqual(L.opt_chunk('void f();\n', {'drain'}), 'void f();\n')

    def test_so_drops_the_xer_term_everywhere(self):
        line = cmp_imm(3, 1, 7).replace('2); ctx->cr', '2) | ((ctx->xer >> 31) & 1u); ctx->cr')
        text = '\n'.join([FNHDR, line, line, '}', ''])
        out = L.opt_chunk(text, {'so'})
        self.assertNotIn('xer', out)
        self.assertEqual(out.count('cr_val = ((a < b) ? 8 : (a > b) ? 4 : 2); ctx->cr'), 2)
        self.assertTrue(L.CMP_RE.match(out.split('\n')[1].strip()))

    def test_so_leaves_record_form_xer_reads_alone(self):
        rec = ADD_DOT
        out = L.opt_chunk(FNHDR + '\n' + rec + '\n}\n', {'so'})
        self.assertIn('(ctx->xer >> 31) & 1u', out)

    def test_mem_header_replacement(self):
        p = os.path.join(RECOMP, 'ppu_recomp.h')
        if not os.path.exists(p):
            self.skipTest('port/recompiled/ppu_recomp.h not present')
        text = L.read_lifted(p)
        self.assertIn(L.MEM_START, text)
        self.assertIn(L.MEM_END, text)
        out = L.opt_header(text)
        self.assertIn('vm_read32_mm', out)
        self.assertIn('vm_write64_mm', out)
        for n in ('vm_read8_mm', 'vm_read16_mm', 'vm_read64_mm', 'vm_write8_mm', 'vm_write16_mm', 'vm_write32_mm',
                  'ppu_mm_take', 'ppu_pgcls'):
            self.assertIn(n, out)
        self.assertNotIn('int64_t ld_span', out)               # the old per-function snapshot is gone
        self.assertIn(L.MEM_END, out)
        self.assertEqual(out[:text.find(L.MEM_START)], text[:text.find(L.MEM_START)])
        self.assertTrue(out.endswith(text[text.find(L.MEM_END):]))
        self.assertEqual(L.opt_header(text), out)               # deterministic

    def test_mem_header_markers_missing_is_an_error(self):
        with self.assertRaises(SystemExit):
            L.opt_header('no markers here')
        with self.assertRaises(SystemExit):
            L.opt_header(L.MEM_END + ' ... ' + L.MEM_START)     # end before start

    def test_mem_header_synthetic(self):
        text = 'A\n' + L.MEM_START + ' old stuff };\nstatic inline int vm_read32_mm(){}\n' + L.MEM_END + '\nB\n'
        out = L.opt_header(text)
        self.assertTrue(out.startswith('A\n'))
        self.assertTrue(out.endswith(L.MEM_END + '\nB\n'))
        self.assertIn('vm_read32_mm', out)
        self.assertNotIn('old stuff', out)


# ---------------------------------------------------------------------------------------------------
# noalias, raw 16-byte access macros (added to lift_opt.py after the first version of this file)
# ---------------------------------------------------------------------------------------------------

class NoaliasAndRawTests(unittest.TestCase):

    def fn(self, extra=()):
        return '\n'.join(['void func_00001000(ppu_context* ctx) {', I + 'PPU_MM_SNAP'] + list(extra) + ['}', ''])

    def test_noalias_marks_every_lifted_function(self):
        text = self.fn() + 'void __attribute__((weak)) func_00002000(ppu_context* ctx) {\n}\nvoid helper(ppu_context* ctx) {\n}\n'
        out = L.opt_chunk(text, {'noalias'})
        self.assertIn('void func_00001000(ppu_context* __restrict ctx) {', out)
        self.assertIn('void __attribute__((weak)) func_00002000(ppu_context* __restrict ctx) {', out)
        self.assertIn('void helper(ppu_context* ctx) {', out)        # not a lifted function: untouched
        self.assertEqual(L.opt_chunk(out, {'noalias'}), out)           # idempotent

    def test_noalias_off_leaves_header_alone(self):
        self.assertEqual(L.opt_chunk(self.fn(), {'cs', 'cr'}), self.fn())

    def test_noalias_with_the_other_function_passes(self):
        body = [cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), set_reg(9, '1'), label(0x2000), RET]
        out = L.opt_chunk(self.fn(body), {'noalias', 'cr'})
        self.assertIn('(ppu_context* __restrict ctx) {', out)
        self.assertNotIn('cr_val', out)
        # the second run (on already restricted text) still finds the function and still changes nothing
        self.assertEqual(L.opt_chunk(out, {'noalias', 'cr'}), out)

    RAW_TEXT = ('#if !defined(PPU_NO_INLINE_LOADS) && !defined(PPU_NO_INLINE_STORES)\n#define vm_write8(a, v)  vm_write8_mm(&_mm, a, v)\n'
                '#define vm_write64(a, v) vm_write64_mm(&_mm, a, v)\n#endif\n\nstatic int x;\n')

    def test_raw_quadword_macros_follow_the_store_macros(self):
        out = L.opt_chunk(self.RAW_TEXT, {'mem'})
        self.assertIn('#define vm_raw_ld16(d, e) vm_raw_ld16_mm(&_mm, d, e)\n', out)
        self.assertIn('#define vm_raw_st16(e, s) vm_raw_st16_mm(&_mm, e, s)\n', out)
        self.assertTrue(out.index('vm_write64_mm(&_mm, a, v)') < out.index('vm_raw_ld16_mm(&_mm'))
        self.assertEqual(out.count('#define vm_raw_ld16('), 1)
        self.assertEqual(L.opt_chunk(out, {'mem'}), out)               # added once
        self.assertEqual(L.opt_chunk(self.RAW_TEXT, {'so'}), self.RAW_TEXT)
        self.assertEqual(L.opt_chunk('no anchor here\n', {'mem'}), 'no anchor here\n')

    def test_raw_quadword_macros_on_the_real_chunk_preamble(self):
        p = os.path.join(RECOMP, 'ppu_recomp_015.cpp')
        if not os.path.exists(p):
            self.skipTest('port/recompiled/ppu_recomp_015.cpp not present')
        head = L.read_lifted(p)[:64 * 1024]
        self.assertIn(L.RAW_ANCHOR, head)
        out = L.opt_chunk(head, {'mem'})
        self.assertEqual(out.count('#define vm_raw_ld16('), 1)
        self.assertEqual(out.count('#define vm_raw_st16('), 1)

    def test_memory_model_header_defines_the_raw_accessors_the_macros_call(self):
        self.assertIn('vm_raw_ld16_mm', L.MEM_V2)
        self.assertIn('vm_raw_st16_mm', L.MEM_V2)


# ---------------------------------------------------------------------------------------------------
# command line, end to end
# ---------------------------------------------------------------------------------------------------

class CommandLineTests(unittest.TestCase):

    def test_cli_round_trip(self):
        body = [FNHDR] + cs_func(middle=[cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000)]) + ['}', '']
        chunk = ('#include "ppu_recomp.h"\n' + DRAIN_TOC + '\n'.join(body))
        hdr = 'x\n' + L.MEM_START + ' old };\n' + L.MEM_END + '\ny\n'
        with tempfile.TemporaryDirectory() as td:
            src, dst = os.path.join(td, 'src'), os.path.join(td, 'dst')
            os.makedirs(src)
            for n, t in (('ppu_recomp.h', hdr), ('ppu_recomp_000.cpp', chunk), ('ppu_recomp_table.cpp', 'table\n'),
                         ('other.txt', 'keep\n')):
                with open(os.path.join(src, n), 'w') as f:
                    f.write(t)
            cmd = [sys.executable, os.path.join(TOOLS, 'lift_opt.py'), src, dst, '-j', '1']
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('lift_opt: 4 files, 4 written', r.stdout)
            with open(os.path.join(dst, 'ppu_recomp_000.cpp')) as f:
                got = f.read()
            self.assertIn('ppu_drain_slow', got)
            self.assertNotIn('cr_val', got)
            self.assertEqual(len([l for l in got.split('\n') if L.CS_SAVE_RE.match(l)]), 0)
            # this tree's default includes mem: the ppu_mm block is replaced by the page-class memory model
            with open(os.path.join(dst, 'ppu_recomp.h')) as f:
                hdr = f.read()
            self.assertNotIn('typedef struct ppu_mm { old };', hdr)
            self.assertIn('ppu_pgcls', hdr)
            self.assertTrue(hdr.startswith('x\n'))
            self.assertTrue(hdr.endswith(L.MEM_END + '\ny\n'))
            with open(os.path.join(dst, 'ppu_recomp_table.cpp')) as f:
                self.assertEqual(f.read(), 'table\n')
            self.assertTrue(os.path.exists(os.path.join(dst, 'ppu_opt_rt.cpp')))
            # a second run changes nothing
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('4 files, 0 written', r.stdout)

    # DEFECT (affects project/CMakeLists.txt's DS_LIFT_OPT hook): main() never removes anything from the destination.
    # After a re-lift that produces fewer chunks (or after a source file is renamed), the old copy of the vanished
    # chunk stays in ${CMAKE_BINARY_DIR}/lift_opt, is picked up by the `file(GLOB RECOMP_SOURCES ...)` of the
    # optimised directory and is compiled and linked next to its replacement (duplicate symbols or stale code).
    # FIX (lift_opt.py main(), after the Pool block):
    #     keep = {os.path.basename(f) for f in files} | ({'ppu_opt_rt.cpp'} if 'drain' in passes else set())
    #     for n in os.listdir(a.dst):
    #         if n not in keep and n.endswith(('.c', '.cpp', '.h')):
    #             os.remove(os.path.join(a.dst, n))
    def test_cli_removes_stale_destination_chunks(self):
        with tempfile.TemporaryDirectory() as td:
            src, dst = os.path.join(td, 'src'), os.path.join(td, 'dst')
            os.makedirs(src)
            for n in ('ppu_recomp_000.cpp', 'ppu_recomp_001.cpp'):
                with open(os.path.join(src, n), 'w') as f:
                    f.write('/* %s */\n' % n)
            cmd = [sys.executable, os.path.join(TOOLS, 'lift_opt.py'), src, dst, '-j', '1']
            self.assertEqual(subprocess.run(cmd, capture_output=True, text=True, timeout=60).returncode, 0)
            os.remove(os.path.join(src, 'ppu_recomp_001.cpp'))
            self.assertEqual(subprocess.run(cmd, capture_output=True, text=True, timeout=60).returncode, 0)
            self.assertFalse(os.path.exists(os.path.join(dst, 'ppu_recomp_001.cpp')))
            self.assertTrue(os.path.exists(os.path.join(dst, 'ppu_opt_rt.cpp')))

    def test_cli_pass_selection_and_bad_pass(self):
        with tempfile.TemporaryDirectory() as td:
            src, dst = os.path.join(td, 'src'), os.path.join(td, 'dst')
            os.makedirs(src)
            with open(os.path.join(src, 'ppu_recomp_000.cpp'), 'w') as f:
                f.write('\n'.join([FNHDR, cmp_imm(3, 0, 7), br(7, EQ, loc(0x2000)), label(0x2000), RET, '}', '']))
            cmd = [sys.executable, os.path.join(TOOLS, 'lift_opt.py'), src, dst, '-j', '1']
            # this tree refuses so and noalias (see REJECT_REASON in lift_opt.py); the selection still works for allowed passes
            for p in ('so', 'noalias'):
                r = subprocess.run(cmd + ['--passes', p], capture_output=True, text=True, timeout=60)
                self.assertNotEqual(r.returncode, 0, p)
                self.assertIn('not enabled for this tree', r.stderr)
            r = subprocess.run(cmd + ['--passes', 'cr'], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(os.path.join(dst, 'ppu_recomp_000.cpp')) as f:
                self.assertNotIn('cr_val', f.read())
            r = subprocess.run(cmd + ['--passes', 'nope'], capture_output=True, text=True, timeout=60)
            self.assertNotEqual(r.returncode, 0)


# ---------------------------------------------------------------------------------------------------
# tail: musttail fragment transfers

TAIL_FUNC = [FNHDR,
             I + 'if (((ctx->cr >> 29) & 1)) { g_trampoline_fn = (void(*)(void*))func_00002000; return; }',
             I + 'switch ((uint32_t)ctx->ctr) { case 0x00001010u: goto loc_00001010;'
                 'case 0x00003000u: { g_trampoline_fn = (void(*)(void*))func_00003000; return; } '
                 'default: ps3_indirect_call(ctx); return; } return;',
             I + 'loc_00001010:',
             I + 'func_00004000(ctx); DRAIN_TRAMPOLINE(ctx);',
             I + '{ g_trampoline_fn = (void(*)(void*))func_00005000; return; }',
             '}', '']


class TailTests(unittest.TestCase):

    def chunk(self, extra=''):
        return '#include "ppu_recomp.h"\n' + DRAIN_TOC + extra + '\n'.join(TAIL_FUNC)

    def test_forms_rewritten(self):
        got = L.opt_chunk(self.chunk(), {'drain', 'tail'})
        self.assertIn('if (((ctx->cr >> 29) & 1)) { PPU_TAIL(func_00002000); }', got)
        self.assertIn('case 0x00003000u: { PPU_TAIL(func_00003000); } default: PPU_TAIL_ICALL(ps3_indirect_call); }', got)
        self.assertIn(I + '{ PPU_TAIL(func_00005000); }', got)
        self.assertIn('func_00004000(ctx); DRAIN_TRAMPOLINE(ctx);', got)   # the macro decides, not the call site
        # definitions right after the drain block, once
        self.assertEqual(got.count(L.TAIL_DEFS), 1)
        self.assertLess(got.index('ppu_drain_slow((void*)(ctx))'), got.index(L.TAIL_DEFS))
        self.assertLess(got.index(L.TAIL_DEFS), got.index(FNHDR))
        self.assertEqual(L.tail_writes(got), 0)

    def test_fallback_is_the_lifter_text(self):
        got = L.opt_chunk(self.chunk(), {'drain', 'tail'})
        self.assertIn('#define PPU_TAIL(f) do { g_trampoline_fn = (void(*)(void*))f; return; } while (0)', got)
        self.assertIn('#define PPU_TAIL_ICALL(f) do { f(ctx); return; } while (0)', got)
        self.assertIn('!defined(DS_TOC_CHECK)', got)

    def test_writer_outside_a_lifted_function_is_counted(self):
        extra = 'static void helper(void) { g_trampoline_fn = (void(*)(void*))func_00006000; }\n'
        got = L.opt_chunk(self.chunk(extra), {'drain', 'tail'})
        self.assertEqual(L.tail_writes(got), 1)

    def test_setjmp_function_is_left_alone(self):
        # a function that calls setjmp is not a tail-call candidate (conservative guard): opt_tail must not touch it
        sj = ['void func_00006000(ppu_context* ctx) {',
              I + 'if (!DS_SETJMP(*(jmp_buf*)_sj)) func_00002000(ctx); } DRAIN_TRAMPOLINE(ctx);',
              I + '{ g_trampoline_fn = (void(*)(void*))func_00005000; return; }',
              '}']
        self.assertEqual(L.opt_tail(list(sj)), sj)
        got = L.opt_chunk(self.chunk('\n'.join(sj) + '\n'), {'drain', 'tail'})
        sj_text = got[got.index('void func_00006000'):]
        sj_text = sj_text[:sj_text.index('\n}')]
        self.assertNotIn('PPU_TAIL', sj_text)
        self.assertIn('{ g_trampoline_fn = (void(*)(void*))func_00005000; return; }', sj_text)
        self.assertIn('PPU_TAIL(func_00005000)', got)     # the other functions still get their tail
        self.assertEqual(L.tail_writes(got), 1)           # the kept write leaves DRAIN_TRAMPOLINE on for this chunk

    def test_no_tail_sites_no_defs(self):
        body = '#include "ppu_recomp.h"\n' + DRAIN_TOC + FNHDR + '\n' + I + 'return;\n}\n'
        got = L.opt_chunk(body, {'drain', 'tail'})
        self.assertNotIn('PPU_TAIL', got)
        self.assertEqual(L.tail_writes(got), 0)

    def run_cli(self, chunk, passes=None):
        with tempfile.TemporaryDirectory() as td:
            src, dst = os.path.join(td, 'src'), os.path.join(td, 'dst')
            os.makedirs(src)
            with open(os.path.join(src, 'ppu_recomp_000.cpp'), 'w') as f:
                f.write(chunk)
            cmd = [sys.executable, os.path.join(TOOLS, 'lift_opt.py'), src, dst, '-j', '1']
            if passes:
                cmd += ['--passes', passes]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            hdr = None
            p = os.path.join(dst, L.TAIL_HDR)
            if os.path.exists(p):
                with open(p) as f:
                    hdr = f.read()
            return r, hdr

    def test_cli_header(self):
        r, hdr = self.run_cli(self.chunk())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('#define LIFT_OPT_TAIL_NODRAIN 1', hdr)
        r, hdr = self.run_cli(self.chunk('static void helper(void) { g_trampoline_fn = (void(*)(void*))func_00006000; }\n'))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('#define LIFT_OPT_TAIL_NODRAIN 0', hdr)
        self.assertIn('DRAIN_TRAMPOLINE kept', r.stdout)

    def test_cli_tail_needs_drain(self):
        r, _ = self.run_cli(self.chunk(), 'tail')
        self.assertNotEqual(r.returncode, 0)



if __name__ == '__main__':
    unittest.main()
