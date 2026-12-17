import unittest

from measure_shader_pressure import analyze


class PressureTests(unittest.TestCase):
    def test_phi_uses_belong_to_edges(self):
        # A join has one live vector, even though its operands differ.
        stats = analyze("""
%f = OpTypeFloat 32
%vec = OpTypeVector %f 4
%entry = OpLabel
OpBranchConditional %condition %yes %no
%yes = OpLabel
%a = OpLoad %vec %p
OpBranch %end
%no = OpLabel
%b = OpLoad %vec %q
OpBranch %end
%end = OpLabel
%v = OpPhi %vec %a %yes %b %no
OpReturnValue %v
OpFunctionEnd
""")
        self.assertEqual(stats["peak"], 4)
        self.assertEqual(stats["live_word_steps"], 20)
        self.assertEqual(stats["phi"], 1)

    def test_backedge_and_invariant(self):
        # The invariant remains live after its last use in the body. The
        # backedge carries the next sum, which is defined after its phi.
        stats = analyze("""
%u = OpTypeInt 32 0
%zero = OpConstant %u 0
%entry = OpLabel
%step = OpLoad %u %p
OpBranch %head
%head = OpLabel
%sum = OpPhi %u %zero %entry %next %body
OpBranchConditional %condition %body %end
%body = OpLabel
%next = OpIAdd %u %sum %step
OpBranch %head
%end = OpLabel
OpReturnValue %sum
OpFunctionEnd
""")
        self.assertEqual(stats["peak"], 2)
        self.assertEqual(stats["live_word_steps"], 13)

    def test_composite_widths_and_function_boundaries(self):
        stats = analyze("""
%u = OpTypeInt 32 0
%n = OpConstant %u 3
%d = OpTypeFloat 64
%col = OpTypeVector %d 2
%mat = OpTypeMatrix %col 2
%array = OpTypeArray %mat %n
%s = OpTypeStruct %array %u
%arg = OpFunctionParameter %s
%entry = OpLabel
OpReturnValue %arg
OpFunctionEnd
%other = OpLabel
OpReturnValue %n
OpFunctionEnd
""")
        self.assertEqual(stats["peak"], 25)
        self.assertEqual(stats["live_word_steps"], 25)


if __name__ == "__main__":
    unittest.main()
