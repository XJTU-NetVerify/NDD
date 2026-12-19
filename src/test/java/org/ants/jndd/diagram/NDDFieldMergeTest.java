package org.ants.jndd.diagram;

import java.util.BitSet;

import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.*;

class NDDFieldMergeTest {
    private static void init(int... widths) {
        // Small node budget exercises automatic collection while translating shared graphs.
        NDD.initNDD(16, 1024, 4096, 1024);
        for (int width : widths) NDD.declareField(width);
        NDD.generateFields();
    }

    private static void checkLayout(int... widths) {
        assertEquals(widths.length - 1, NDD.getFieldNum());
        for (int f = 0; f < widths.length; f++) {
            assertEquals(widths[f], NDD.getBDDVars(f).length);
            for (int bit = 0; bit < widths[f]; bit++) {
                assertEquals(widths[f] - 1 - bit, NDD.getBackendVariableId(f, bit));
                assertEquals(f, NDD.getField(NDD.getVar(f, bit)));
                assertEquals(NDD.getNotVar(f, bit), NDD.not(NDD.getVar(f, bit)));
            }
        }
    }

    // Compare complete bit strings, independently of how the fields split them.
    private static BitSet assignments(int root) {
        BitSet values = new BitSet();
        long count = NDD.allSat(root, assignment -> {
            int value = 0;
            for (int[] field : assignment) {
                for (int bit : field) value = (value << 1) | bit;
            }
            values.set(value);
            return true;
        });
        assertEquals(values.cardinality(), count);
        assertEquals((double) count, NDD.satCount(root));
        return values;
    }

    private static int[] sampleRoots() {
        int tail = NDD.ref(NDD.or(NDD.getVar(3, 0), NDD.getNotVar(4, 0)));
        int right = NDD.ref(NDD.and(NDD.getVar(2, 0), tail));
        int left = NDD.ref(NDD.or(NDD.getVar(1, 0), NDD.getNotVar(1, 1)));
        int path = NDD.ref(NDD.and(left, right));
        int skip = NDD.ref(NDD.and(NDD.getVar(0, 0), tail));
        int root = NDD.ref(NDD.or(path, skip));
        return new int[]{root, right, root, left, tail, NDD.getFalse(), NDD.getTrue()};
    }

    private static BitSet[] snapshot(int[] roots) {
        BitSet[] result = new BitSet[roots.length];
        for (int i = 0; i < roots.length; i++) result[i] = assignments(roots[i]);
        return result;
    }

    private static void collect() {
        NDD.gc();
        NDD.gcLabelEngine();
    }

    @Test
    void everySinglePairPreservesAllAssignmentsAndRootOrder() {
        int[][] layouts = {{3, 1, 1, 1}, {1, 3, 1, 1}, {1, 2, 2, 1}, {1, 2, 1, 2}};
        for (int left = 0; left < layouts.length; left++) {
            init(1, 2, 1, 1, 1);
            int[] roots = sampleRoots();
            int[] input = roots.clone();
            BitSet[] before = snapshot(roots);
            int[] merged = NDD.mergeAdjacentFields(roots, left, left + 1);
            assertArrayEquals(input, roots);
            collect();
            checkLayout(layouts[left]);
            assertArrayEquals(before, snapshot(merged));
            assertEquals(merged[0], merged[2]);
            NDD.deref(merged[0]);
            collect();
            assertEquals(before[2], assignments(merged[2]));
            for (int i = 1; i < merged.length; i++) NDD.deref(merged[i]);
            collect();
            assertEquals(12, NDD.getNodeCount()); // Only permanent positive and negative literals.
        }
    }

    @Test
    void oddTailOperationsAndRepeatedMerges() {
        init(1, 2, 1, 1, 1);
        int[] roots = sampleRoots();
        BitSet[] before = snapshot(roots);
        roots = NDD.mergeAllAdjacentFields(roots);
        collect();
        checkLayout(3, 2, 1);
        assertArrayEquals(before, snapshot(roots));
        int filtered = NDD.ref(NDD.and(roots[0], NDD.getNotVar(0, 2)));
        BitSet expected = assignments(filtered);
        int[] next = NDD.mergeAdjacentFields(new int[]{filtered, roots[0]}, 1, 2);
        checkLayout(3, 3);
        assertEquals(expected, assignments(next[0]));
        next = NDD.mergeAllAdjacentFields(next);
        collect();
        checkLayout(6);
        assertEquals(expected, assignments(next[0]));
        assertEquals(before[0], assignments(next[1]));
        assertEquals(next[0], NDD.and(next[1], NDD.getNotVar(0, 2)));
        assertEquals(NDD.getTrue(), NDD.exist(next[1], 0));
        for (int value = 0; value < 64; value++) {
            assertEquals(expected.get(value), NDD.isTrue(NDD.restrict(next[0], 0, (long) value)));
        }
        assertThrows(IllegalStateException.class, () -> NDD.mergeAllAdjacentFields(rootsForTrue()));
    }

    private static int[] rootsForTrue() {
        return new int[]{NDD.getTrue()};
    }

    @Test
    void discardsOmittedRootsAndReencodesWithCurrentVariableMapping() {
        init(2, 1);
        int[] vars = {NDD.getBDDVars(0)[0], NDD.getBDDVars(0)[1], NDD.getBDDVars(1)[0]};
        int old = NDD.ref(NDD.encodeAtMostKFailureVarsSorted(NDD.getBDDEngine(), vars, 0, 1, 0));
        assertEquals(1.0, NDD.satCount(old));
        int[] kept = NDD.mergeAllAdjacentFields(rootsForTrue());
        assertEquals(NDD.getTrue(), kept[0]);
        assertEquals(6, NDD.getNodeCount());
        collect();
        int current = NDD.ref(NDD.encodeAtMostKFailureVarsSorted(
                NDD.getBDDEngine(), NDD.getBDDVars(0), 0, 0, 0));
        assertEquals(1.0, NDD.satCount(current));
        assertTrue(NDD.isTrue(NDD.restrict(current, 0, 7L)));
        NDD.deref(current);
    }

    @Test
    void mergeSixteenFieldsAndReuseTheResult() {
        int[] widths = new int[16];
        java.util.Arrays.fill(widths, 16);
        init(widths);
        int root = NDD.getTrue();
        for (int i = 0; i < 16; i++) root = NDD.andTo(root, NDD.getVar(i, i));
        for (int width : new int[]{32, 64}) {
            root = NDD.mergeAllAdjacentFields(new int[]{root})[0];
            collect();
            assertEquals(256 / width, NDD.getFieldNum() + 1);
            int rebuilt = NDD.getTrue();
            for (int i = 0; i < 16; i++) {
                int index = i * 16 + i;
                rebuilt = NDD.andTo(rebuilt, NDD.getVar(index / width, index % width));
            }
            assertEquals(root, rebuilt);
            assertEquals(Math.scalb(1.0, 240), NDD.satCount(root));
            NDD.deref(rebuilt);
        }
    }

    @Test
    void rejectsInvalidInputBeforeChangingLayout() {
        init(1, 2, 3);
        int[] valid = {NDD.ref(NDD.and(NDD.getVar(0, 0), NDD.getVar(2, 1)))};
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAllAdjacentFields(null));
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAllAdjacentFields(new int[0]));
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAdjacentFields(valid, 0, 2));
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAdjacentFields(valid, 2, 1));
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAdjacentFields(valid, 2, 3));
        assertThrows(IllegalArgumentException.class, () -> NDD.mergeAllAdjacentFields(new int[]{valid[0], -1}));
        collect();
        checkLayout(1, 2, 3);
        assertEquals(16.0, NDD.satCount(valid[0]));
    }

    @Test
    void rejectsNonBddAndMixedLayouts() {
        for (NDD.LabelMode mode : NDD.LabelMode.values()) {
            if (mode == NDD.LabelMode.BDD) continue;
            for (boolean mixed : new boolean[]{true, false}) {
                NDD.initNDD(128, 1024, 4096, 1024);
                NDD.declareField(2, mixed ? NDD.LabelMode.BDD : mode);
                NDD.declareField(2, mode);
                NDD.generateFields();
                assertThrows(UnsupportedOperationException.class, () -> NDD.mergeAllAdjacentFields(rootsForTrue()));
                assertThrows(UnsupportedOperationException.class, () -> NDD.mergeAdjacentFields(rootsForTrue(), 0, 1));
            }
        }
    }
}
