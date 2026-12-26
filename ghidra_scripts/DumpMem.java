// Write the program's initialised memory blocks to one flat file + index (script arg: output prefix). Run -readOnly.
import ghidra.app.script.GhidraScript;
import java.io.*;
public class DumpMem extends GhidraScript {
    @Override
    public void run() throws Exception {
        String p = getScriptArgs()[0];
        try (var o = new FileOutputStream(p + ".bin"); var x = new PrintWriter(p + ".idx")) {
            long off = 0;
            for (var b : currentProgram.getMemory().getBlocks()) {
                if (!b.isInitialized()) continue;
                byte[] d = new byte[(int) b.getSize()];
                b.getBytes(b.getStart(), d); o.write(d);
                x.println(Long.toHexString(b.getStart().getOffset()) + " " + Long.toHexString(off) + " " + Long.toHexString(d.length) + " " + b.getName());
                off += d.length;
            }
        }
    }
}
