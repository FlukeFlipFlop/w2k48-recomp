// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Reports what Ghidra found in a loaded PS Vita module: the Thumb/ARM census
// (assumption A09 of the Gemini plan) plus a function list for the recompiler.
//
// Args: <out_functions.csv>
//@category PSVita

import java.io.FileWriter;
import java.io.PrintWriter;
import java.math.BigInteger;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.lang.RegisterValue;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;

public class VitaCensus extends GhidraScript {

	private static final long UNKNOWN = -1;

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		String outCsv = args.length > 0 ? args[0] : null;

		Register tmode = currentProgram.getRegister("TMode");
		FunctionIterator funcs = currentProgram.getFunctionManager().getFunctions(true);

		long thumb = 0, arm = 0, unknown = 0;
		long thumbBytes = 0, armBytes = 0;
		PrintWriter out = outCsv == null ? null : new PrintWriter(new FileWriter(outCsv));
		if (out != null) {
			out.println("address,name,mode,size,thunk,name_source");
		}
		while (funcs.hasNext() && !monitor.isCancelled()) {
			Function f = funcs.next();
			Address entry = f.getEntryPoint();
			long mode = UNKNOWN;
			if (tmode != null) {
				RegisterValue rv = currentProgram.getProgramContext().getRegisterValue(tmode, entry);
				if (rv != null) {
					BigInteger v = rv.getUnsignedValue();
					if (v != null) {
						mode = v.longValue();
					}
				}
			}
			String modeStr = mode == 1 ? "thumb" : mode == 0 ? "arm" : "unknown";
			if (mode == 1) {
				thumb++;
				thumbBytes += f.getBody().getNumAddresses();
			}
			else if (mode == 0) {
				arm++;
				armBytes += f.getBody().getNumAddresses();
			}
			else {
				unknown++;
			}
			if (out != null) {
				out.println(String.format("%s,%s,%s,%d,%b,%s", entry, f.getName(),
					modeStr, f.getBody().getNumAddresses(), f.isThunk(),
					f.getSymbol().getSource()));
			}
		}
		if (out != null) {
			out.close();
		}

		println("=== VitaCensus: " + currentProgram.getName() + " ===");
		println("image base      : " + currentProgram.getImageBase());
		StringBuilder blocks = new StringBuilder();
		for (ghidra.program.model.mem.MemoryBlock b : currentProgram.getMemory().getBlocks()) {
			if (blocks.length() > 0) {
				blocks.append(", ");
			}
			blocks.append(b.getName()).append(" [").append(b.getStart()).append("-")
				.append(b.getEnd()).append("]");
		}
		println("memory blocks   : " + currentProgram.getMemory().getBlocks().length + " " + blocks);
		println("functions       : " + (thumb + arm + unknown));
		println("  Thumb (TMode=1): " + thumb + "  (" + thumbBytes + " bytes)");
		println("  ARM   (TMode=0): " + arm + "  (" + armBytes + " bytes)");
		println("  unknown mode   : " + unknown);
		println("symbols         : " + currentProgram.getSymbolTable().getNumSymbols());
		if (outCsv != null) {
			println("wrote " + outCsv);
		}
	}
}
