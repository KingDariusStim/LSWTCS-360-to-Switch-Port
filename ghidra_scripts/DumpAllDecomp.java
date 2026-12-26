// Decompile every function of the program to one searchable file (script arg: output path). Run -readOnly.
import ghidra.app.decompiler.*;
import ghidra.app.decompiler.parallel.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import java.io.PrintWriter;
import java.util.*;

public class DumpAllDecomp extends GhidraScript {
    @Override
    public void run() throws Exception {
        // functions reached only through tables (script commands, vtables) are missing from the analysis: add them
        int made = 0;
        for (var b : currentProgram.getMemory().getBlocks()) {
            if (!b.isInitialized() || b.isExecute()) continue;
            byte[] d = new byte[(int) b.getSize()];
            b.getBytes(b.getStart(), d);
            for (int i = 0; i + 4 <= d.length; i += 4) {
                long v = (d[i] & 255L) | (d[i+1] & 255L) << 8 | (d[i+2] & 255L) << 16 | (d[i+3] & 255L) << 24;
                var a = toAddr(v);
                var tb = currentProgram.getMemory().getBlock(a);
                if (tb == null || !tb.isExecute() || (v & 15) != 0 || getFunctionContaining(a) != null) continue;
                byte p = getByte(a.subtract(1));
                if (p != (byte) 0xCC && p != (byte) 0x90 && p != (byte) 0xC3 && p != 0) continue;
                try { disassemble(a); if (createFunction(a, null) != null) made++; } catch (Exception e) { }
            }
        }
        println("table functions added: " + made);
        List<Function> fs = new ArrayList<>();
        for (Function f : currentProgram.getFunctionManager().getFunctions(true)) fs.add(f);
        Map<Long, String> res = new TreeMap<>();
        DecompilerCallback<Void> cb = new DecompilerCallback<>(currentProgram, new DecompileConfigurer() {
            public void configure(DecompInterface d) { d.toggleCCode(true); d.toggleSyntaxTree(false); }
        }) {
            public Void process(DecompileResults r, ghidra.util.task.TaskMonitor m) {
                var df = r.getDecompiledFunction();
                synchronized (res) { res.put(r.getFunction().getEntryPoint().getOffset(), df == null ? "// failed" : df.getC()); }
                return null;
            }
        };
        cb.setTimeout(60);
        ParallelDecompiler.decompileFunctions(cb, fs, monitor);
        try (PrintWriter o = new PrintWriter(getScriptArgs()[0])) {
            for (var e : res.entrySet()) { o.println("// ==== " + Long.toHexString(e.getKey())); o.println(e.getValue()); }
        }
        println("functions written: " + res.size());
    }
}
