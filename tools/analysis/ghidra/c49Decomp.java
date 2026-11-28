// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Args: <outdir> <addr> [<addr> ...] - decompile the function containing each address into
// <outdir>/0x<entry>.c, which is the naming the decompilation corpus uses.
//@category PSVita
import java.io.File;
import java.io.PrintWriter;
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class c49Decomp extends GhidraScript {
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File dir = new File(args[0]);
        dir.mkdirs();
        DecompInterface ifc = new DecompInterface();
        ifc.openProgram(currentProgram);
        for (int i = 1; i < args.length; i++) {
            Address addr = currentProgram.getAddressFactory().getDefaultAddressSpace()
                .getAddress(Long.decode(args[i]));
            Function f = getFunctionContaining(addr);
            if (f == null) { println("no function at " + args[i]); continue; }
            DecompileResults res = ifc.decompileFunction(f, 120, monitor);
            String c = (res.getDecompiledFunction() == null) ? "(failed)"
                : res.getDecompiledFunction().getC();
            PrintWriter out = new PrintWriter(new File(dir, "0x" + f.getEntryPoint() + ".c"));
            out.println("// " + f.getName() + " @" + f.getEntryPoint() + " size=" + f.getBody().getNumAddresses());
            out.println(c);
            out.close();
            println("wrote 0x" + f.getEntryPoint() + " (" + f.getName() + ")");
        }
        ifc.dispose();
    }
}
