"""x87 instructions that used to be dropped without a word (found in Conker's
voice codec): fxtract, fcmovcc, fisttp, ficom / ficomp; and the way out for the
rest is RECOMP_UNIMPL, never a bare comment."""
import unittest

from .disasm import BasicBlock, Instruction, Operand
from .lifter import Lifter, lift_basic_block


def ins(mnemonic, op_str='', ops=(), address=0):
    i = Instruction(address, 2, mnemonic, op_str, '')
    i.operands = list(ops)
    return i


def st(n):
    return Operand(type='reg', reg=f'st({n})')


def mem(size):
    return Operand(type='mem', mem_base='esp', mem_size=size)


class X87MovesTest(unittest.TestCase):
    def one(self, *a, **k):
        return '\n'.join(Lifter().lift_instruction(ins(*a, **k)))

    def test_fxtract_pushes_the_significand_over_the_exponent(self):
        c = self.one('fxtract')
        self.assertIn('recomp_fxtract(fp_top(), &_m)', c)
        self.assertLess(c.index('fp_top() = _e'), c.index('fp_push(_m)'))

    def test_fisttp_truncates_and_pops(self):
        for size in (2, 4, 8):
            c = self.one('fisttp', '[esp]', [mem(size)])
            # upstream v0.17.0's fist/fistp/fisttp handler: RC forced to 3
            self.assertIn(f'recomp_fist(fp_top(), 0x0C00u, {size * 8})', c)
            self.assertIn('fp_pop()', c)

    def test_ficom_compares_with_the_integer(self):
        for m, pops in (('ficom', 0), ('ficomp', 1)):
            c = self.one(m, '[esp]', [mem(2)])
            self.assertIn('RECOMP_FCMP(fp_top(), (double)SMEM16(', c)
            self.assertEqual(c.count('fp_pop()'), pops)

    def test_fcmov_moves_on_the_last_compare(self):
        bb = BasicBlock(0)
        bb.instructions = [
            ins('fcomi', 'st(2)', [st(2)], 0),  # Capstone: one operand
            ins('fxch', 'st(2)', [st(2)], 2),
            ins('fcmovnbe', 'st(0), st(2)', [st(0), st(2)], 4),
        ]
        out = lift_basic_block(Lifter(), bb)
        c = '\n'.join(out[0] if isinstance(out, tuple) else out)
        # Since upstream v0.17.0 fcomi leaves an EFLAGS snapshot in _fa
        # (CF bit 0, ZF bit 6); nbe = CF and ZF both clear.
        self.assertRegex(c, r'if \(\(!\(_fa & 1u\) && !\(_fa & 0x40u\)\).*\) '
                            r'fp_top\(\) = g_fp_stack\[\(g_fp_top \+ 2\) & 7\];')

    def test_the_rest_is_reported_when_reached(self):
        self.assertIn('RECOMP_UNIMPL(', self.one('fbld', 'tbyte ptr [esp]', [mem(10)]))


if __name__ == '__main__':
    unittest.main()
