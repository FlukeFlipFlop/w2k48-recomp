// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Seeds a PS Vita eboot in Ghidra before auto-analysis.
//
// The eboot has no section headers and its ELF e_entry is not a code address
// (it encodes the SCE module-info location), so Ghidra has no entry point to
// start from. This pre-script:
//   * puts the text segment in Thumb mode at the known module_start,
//   * disassembles there and creates a function so recursive descent can run,
//   * labels every imported function/variable entry slot from the inventory CSV
//     produced by tools/analysis/vita_imports.py.
//
// Args: <imports.csv> <module_start_address_hex>
//@category PSVita

import java.io.BufferedReader;
import java.io.FileReader;
import ghidra.app.script.GhidraScript;
import java.math.BigInteger;

import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.symbol.SourceType;

public class VitaSeed extends GhidraScript {

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 2) {
			println("VitaSeed: need <imports.csv> <module_start>");
			return;
		}
		String csv = args[0];
		long moduleStart = Long.decode(args[1]).longValue();

		// Thumb is the dominant mode (A09); seed it over the text segment so the
		// first disassembly is right, then let recursive descent spread it.
		Register tmode = currentProgram.getRegister("TMode");
		if (tmode == null) {
			println("VitaSeed: no TMode register; is the language ARM?");
			return;
		}
		if (moduleStart != 0) {
			Address start = currentProgram.getAddressFactory().getDefaultAddressSpace()
				.getAddress(moduleStart);
			currentProgram.getProgramContext().setValue(tmode, start, start.add(0x1FF),
				BigInteger.valueOf(1));
			disassemble(start);
			if (getFunctionAt(start) == null) {
				createFunction(start, "module_start");
			}
			println("VitaSeed: seeded Thumb module_start at " + start);
		}
		else {
			println("VitaSeed: no module_start (0); relying on auto-analysis");
		}

		// Label import entry slots: at runtime the loader writes the resolved
		// function pointer / data pointer there.
		int labelled = 0, skipped = 0;
		try (BufferedReader in = new BufferedReader(new FileReader(csv))) {
			String line = in.readLine(); // header
			while ((line = in.readLine()) != null) {
				String[] parts = line.split(",");
				if (parts.length < 8 || parts[7].isEmpty()) {
					continue;
				}
				long addr = Long.decode(parts[7]).longValue();
				String name = parts[4];
				if (name.isEmpty()) {
					continue;
				}
				Address a = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(addr);
				String label = ("func".equals(parts[2]) ? "imp_" : "impvar_") + name;
				try {
					currentProgram.getSymbolTable().createLabel(a, label, SourceType.IMPORTED);
					labelled++;
				}
				catch (Exception e) {
					skipped++;
				}
			}
		}
		println("VitaSeed: labelled " + labelled + " import slots (" + skipped + " skipped)");
	}
}
