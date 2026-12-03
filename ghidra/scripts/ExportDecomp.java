// Exports decompiled C of every function into <outdir>/<binary>/<addr>_<name>.c
// plus an index file (address, name, size, calls).
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.*;
import java.io.*;

public class ExportDecomp extends GhidraScript {
    @Override
    public void run() throws Exception {
        String outRoot = getScriptArgs().length > 0 ? getScriptArgs()[0] : "/tmp/decomp";
        File out = new File(outRoot, currentProgram.getName());
        out.mkdirs();
        DecompInterface di = new DecompInterface();
        di.toggleCCode(true);
        di.openProgram(currentProgram);
        PrintWriter idx = new PrintWriter(new FileWriter(new File(out, "_index.tsv")));
        FunctionIterator it = currentProgram.getFunctionManager().getFunctions(true);
        int n = 0, failed = 0;
        while (it.hasNext() && !monitor.isCancelled()) {
            Function f = it.next();
            if (f.isThunk() || f.isExternal()) continue;
            String addr = f.getEntryPoint().toString();
            idx.println(addr + "\t" + f.getName() + "\t" + f.getBody().getNumAddresses());
            DecompileResults r = di.decompileFunction(f, 60, monitor);
            String name = f.getName().replaceAll("[^A-Za-z0-9_@$.]", "_");
            if (name.length() > 100) name = name.substring(0, 100);
            try (PrintWriter w = new PrintWriter(new FileWriter(new File(out, addr + "_" + name + ".c")))) {
                if (r != null && r.decompileCompleted()) w.print(r.getDecompiledFunction().getC());
                else { w.println("// decompile failed"); failed++; }
            }
            if (++n % 500 == 0) println("decompiled " + n);
        }
        idx.close();
        println("done: " + n + " functions, " + failed + " failed");
    }
}
