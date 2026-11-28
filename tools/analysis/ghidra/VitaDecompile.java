// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Decompiles the functions at the given addresses into an output directory.
//
// VitaXref decompiles the functions that *reference* something; this one takes the addresses
// themselves, which is what you want once a reference listing has told you which function to read.
// It never creates functions: an address that is not the entry of an existing function is reported
// and skipped, so the output is always the analysis Ghidra itself believes in.
//
// Args: <outdir> <addr> [<addr> ...]
//@category PSVita

import java.io.File;
import java.io.PrintWriter;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class VitaDecompile extends GhidraScript {

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 2) {
			printerr("usage: VitaDecompile.java <outdir> <addr> ...");
			return;
		}
		File outDir = new File(args[0]);
		if (!outDir.isDirectory() && !outDir.mkdirs()) {
			printerr("cannot create " + outDir);
			return;
		}

		DecompInterface decomp = new DecompInterface();
		decomp.openProgram(currentProgram);

		for (int i = 1; i < args.length; i++) {
			final String text = args[i];
			Address addr;
			try {
				addr = currentProgram.getAddressFactory().getDefaultAddressSpace()
					.getAddress(Long.decode(text));
			}
			catch (NumberFormatException e) {
				println("### " + text + " -> not an address");
				continue;
			}
			Function f = getFunctionAt(addr);
			if (f == null) {
				f = getFunctionContaining(addr);
			}
			if (f == null) {
				println("### " + text + " -> no function");
				continue;
			}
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
			println("### " + text + " -> " + f.getName() + " @ " + f.getEntryPoint()
				+ "  wrote " + out.getName());
		}
		decomp.dispose();
	}
}
