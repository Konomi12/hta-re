// Create functions at every entry of a vtable and export their decompiled C.
// args: <vtable_address_hex> <count> <outdir>
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import java.io.*;

public class VtableFunctions extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        Address vt = toAddr(Long.parseLong(a[0].replace("0x", ""), 16));
        int count = Integer.parseInt(a[1]);
        File out = new File(a[2], currentProgram.getName());
        out.mkdirs();
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        int created = 0, exported = 0;
        for (int i = 0; i < count; i++) {
            Address target = toAddr(getInt(vt.add(4L * i)) & 0xffffffffL);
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
        println("vtable functions: created " + created + ", exported " + exported + " of " + count);
    }
}
