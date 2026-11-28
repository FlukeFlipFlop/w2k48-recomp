// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Args: <addr> [<addr> ...] - print every reference to each address and the function it is in.
//@category PSVita
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

public class c53Refs extends GhidraScript {
    public void run() throws Exception {
        for (String arg : getScriptArgs()) {
            Address addr = currentProgram.getAddressFactory().getDefaultAddressSpace()
                .getAddress(Long.decode(arg));
            println("== refs to " + addr);
            Reference[] refs = getReferencesTo(addr);
            if (refs.length == 0) { println("  (none)"); }
            for (Reference ref : refs) {
                Address from = ref.getFromAddress();
                Function f = getFunctionContaining(from);
                println("  from " + from + " type=" + ref.getReferenceType() + " in " +
                        (f == null ? "?" : f.getName() + "@" + f.getEntryPoint()));
            }
        }
    }
}
