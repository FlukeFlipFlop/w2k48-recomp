// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Walks the call graph backwards from a set of addresses and dumps the callers.
//
// Used for reading the game's own logic (e.g. the frame loop) rather than the
// loader: give it the import stub addresses or symbol names you care about, and
// it reports every reference, the function containing it, and writes each
// distinct caller's decompiled C to <outdir> so it can be read afterwards.
//
// Args: <outdir> <addr-or-name> [<addr-or-name> ...]
//@category PSVita

import java.io.File;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;

public class VitaXref extends GhidraScript {

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	private Address resolve(String text) {
		if (text.startsWith("0x") || text.startsWith("0X")) {
			return addr(Long.decode(text));
		}
		// A symbol name: take the last one, import stubs are created per slot.
		Symbol found = null;
		SymbolIterator it = currentProgram.getSymbolTable().getSymbols(text);
		while (it.hasNext()) {
			found = it.next();
		}
		return found != null ? found.getAddress() : null;
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 2) {
			printerr("usage: VitaXref.java <outdir> <addr-or-name> ...");
			return;
		}
		File outDir = new File(args[0]);
		if (!outDir.isDirectory() && !outDir.mkdirs()) {
			printerr("cannot create " + outDir);
			return;
		}

		DecompInterface decomp = new DecompInterface();
		decomp.openProgram(currentProgram);

		Map<String, Function> callers = new LinkedHashMap<>();
		for (int i = 1; i < args.length; i++) {
			Address target = resolve(args[i]);
			if (target == null) {
				println("### " + args[i] + " -> not found");
				continue;
			}
			Symbol sym = getSymbolAt(target);
			println("### " + args[i] + " -> " + target
				+ (sym != null ? " (" + sym.getName() + ")" : ""));
			Reference[] refs = getReferencesTo(target);
			List<String> sites = new ArrayList<>();
			for (Reference r : refs) {
				Function caller = getFunctionContaining(r.getFromAddress());
				String who = caller == null ? "(no function)"
					: caller.getName() + " @ " + caller.getEntryPoint();
				sites.add("    " + r.getFromAddress() + "  in " + who
					+ "  [" + r.getReferenceType() + "]");
				if (caller != null) {
					callers.putIfAbsent(caller.getEntryPoint().toString(), caller);
				}
			}
			println("  " + refs.length + " reference(s)");
			for (String s : sites) {
				println(s);
			}
		}

		println("");
		println("caller functions: " + callers.size());
		for (Function f : callers.values()) {
			String name = f.getName() + "_" + f.getEntryPoint();
			File out = new File(outDir, name.replaceAll("[^A-Za-z0-9_.-]", "_") + ".c");
			DecompileResults res = decomp.decompileFunction(f, 90, monitor);
			try (PrintWriter pw = new PrintWriter(out)) {
				pw.println("// " + f.getName() + " @ " + f.getEntryPoint()
					+ "  size=" + f.getBody().getNumAddresses()
					+ "  sig=" + f.getSignature());
				if (res != null && res.decompileCompleted()) {
					pw.println(res.getDecompiledFunction().getC());
				}
				else {
					pw.println("// decompilation failed: "
						+ (res == null ? "no result" : res.getErrorMessage()));
				}
			}
			println("  wrote " + out.getName() + "  (" + f.getSignature() + ")");
		}
		decomp.dispose();
	}
}
