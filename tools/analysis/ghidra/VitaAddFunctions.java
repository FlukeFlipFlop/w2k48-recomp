// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Creates the Thumb functions the loader's analysis missed, then dumps their C.
//
// Some of this game's code is only reached through function pointers, so a
// recursive-descent loader never sees a direct call and leaves the bytes
// undefined. This marks them as Thumb, disassembles, creates the function with
// its frame, and (unless -nodecompile) writes the decompiled C to <outdir>.
//
// Args: <outdir> <addr> [<addr> ...] [-nodecompile] [-clear=0x300]
//@category PSVita

import java.io.File;
import java.io.PrintWriter;
import java.math.BigInteger;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;

public class VitaAddFunctions extends GhidraScript {

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 2) {
			printerr("usage: VitaAddFunctions.java <outdir> <addr> ... [-nodecompile]");
			return;
		}
		File outDir = new File(args[0]);
		boolean decompile = true;
		Register tmode = currentProgram.getProgramContext().getRegister("TMode");

		long clearSize = 0x300;
		for (String a : args) {
			if (a.startsWith("-clear=")) {
				clearSize = Long.decode(a.substring("-clear=".length()));
			}
		}
		DecompInterface decomp = null;
		if (decompile) {
			for (String a : args) {
				if ("-nodecompile".equals(a)) {
					decompile = false;
				}
			}
			if (decompile) {
				decomp = new DecompInterface();
				decomp.openProgram(currentProgram);
			}
		}
		if (!outDir.isDirectory()) {
			outDir.mkdirs();
		}

		for (int i = 1; i < args.length; i++) {
			if (args[i].startsWith("-")) {
				continue;
			}
			Address at = addr(Long.decode(args[i]));
			Function existing = getFunctionAt(at);
			if (existing != null) {
				println(args[i] + " already a function: " + existing.getName());
				continue;
			}

			// The loader analysed this region as ARM, so its instructions have to
			// be dropped before the context can be switched to Thumb.
			Address end = at.add(clearSize);
			clearListing(at, end);
			if (tmode != null) {
				currentProgram.getProgramContext().setValue(tmode, at, end,
					BigInteger.ONE);
			}
			disassemble(at);

			int count = 0;
			Address walk = at;
			while (count < 400 && getInstructionAt(walk) == null) {
				walk = walk.add(2);
				count++;
				if (count > 8) {
					break;
				}
			}
			Function f = createFunction(at, null);
			if (f == null) {
				printerr("could not create a function at " + at);
				continue;
			}
			println("created " + f.getName() + " @ " + at + "  size="
				+ f.getBody().getNumAddresses());

			if (decompile && decomp != null) {
				DecompileResults res = decomp.decompileFunction(f, 120, monitor);
				String name = args[i].replace("0x", "") + "_" + f.getName();
				File out = new File(outDir, name.replaceAll("[^A-Za-z0-9_.-]", "_") + ".c");
				try (PrintWriter pw = new PrintWriter(out)) {
					pw.println("// " + f.getName() + " @ " + at + "  sig=" + f.getSignature());
					if (res != null && res.decompileCompleted()) {
						pw.println(res.getDecompiledFunction().getC());
					}
					else {
						pw.println("// decompilation failed: "
							+ (res == null ? "no result" : res.getErrorMessage()));
					}
				}
				println("  wrote " + out.getName());
			}
		}
		if (decomp != null) {
			decomp.dispose();
		}
	}
}
