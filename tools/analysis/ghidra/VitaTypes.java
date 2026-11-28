// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Reports how much structure information a program carries: the data types
// VitaLoader Redux (and any imported headers) added, and the type applied at
// given addresses.
//
// Used to answer "does the decompiler see structs, or only raw offsets?".
//
// Args: [address ...]  (hex, e.g. 0x813F4250)
//@category PSVita

import java.math.BigInteger;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.DataType;
import ghidra.program.model.data.DataTypeManager;
import ghidra.program.model.listing.Data;
import ghidra.program.model.symbol.Symbol;

public class VitaTypes extends GhidraScript {

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	@Override
	public void run() throws Exception {
		DataTypeManager dtm = currentProgram.getDataTypeManager();
		int total = 0, sce = 0, structures = 0;
		java.util.List<String> sceNames = new java.util.ArrayList<>();
		java.util.Iterator<DataType> it = dtm.getAllDataTypes();
		while (it.hasNext()) {
			DataType dt = it.next();
			total++;
			if (dt instanceof ghidra.program.model.data.Structure) {
				structures++;
			}
			if (dt.getName().startsWith("Sce") || dt.getName().startsWith("sce")) {
				sce++;
				sceNames.add(dt.getName());
			}
		}
		println("=== VitaTypes: " + currentProgram.getName() + " ===");
		println("data types in program      : " + total + " (" + structures + " structs)");
		println("data types named Sce*/sce* : " + sce + " " + sceNames);

		for (String arg : getScriptArgs()) {
			long v = Long.decode(arg);
			Address a = addr(v);
			Data d = getDataAt(a);
			Symbol s = getSymbolAt(a);
			String type = d != null ? d.getDataType().getName() + " (len "
				+ d.getLength() + ")" : "(no data applied)";
			println(String.format("%s  type=%-42s symbol=%s", a, type,
				s != null ? s.getName() : "-"));
		}
	}
}
