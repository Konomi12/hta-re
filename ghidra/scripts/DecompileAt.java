// Create functions at given addresses and export their decompiled C.
// args: <outdir> <addr_hex> [addr_hex...]
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import java.io.*;

public class DecompileAt extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        int count = a.length - 1;
        File out = new File(a[0], currentProgram.getName());
        out.mkdirs();
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        int created = 0, exported = 0;
        for (int i = 0; i < count; i++) {
            Address target = toAddr(Long.parseLong(a[i + 1].replace("0x", ""), 16));
            Function f = getFunctionAt(target);
            if (f == null) {
                new DisassembleCommand(target, null, true).applyTo(currentProgram, monitor);
                new CreateFunctionCmd(target).applyTo(currentProgram, monitor);
                f = getFunctionAt(target);
                if (f != null) created++;
            }
            if (f == null) { println("could not create function at " + target); continue; }
            DecompileResults r = di.decompileFunction(f, 60, monitor);
            String name = target.toString() + "_" + f.getName().replaceAll("[^A-Za-z0-9_@$.]", "_");
            try (PrintWriter w = new PrintWriter(new FileWriter(new File(out, name + ".c")))) {
                if (r != null && r.decompileCompleted()) { w.print(r.getDecompiledFunction().getC()); exported++; }
                else w.println("// decompile failed");
            }
        }
        println("decompileAt: created " + created + ", exported " + exported + " of " + count);
    }
}
