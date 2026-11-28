// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Applies the imported vitasdk prototypes to the import stubs in the eboot.
//
// Parsing the headers (tools/analysis/ghidra/VitaParseCHeaders.java) only puts the SDK
// types into the data type manager; nothing in the program refers to them yet, so
// a call to an imported library function still decompiles with every struct argument reduced to a raw offset (plain
// integers or raw pointers). Import stubs are the one
// place where the SDK prototypes are known for certain, because we know the NID,
// so matching them up by name is what makes the header import pay off: the
// decompiler then propagates the parameter types into every caller.
//
// Import entries are read from the inventory written by tools/analysis/vita_imports.py,
// so the NID->name mapping stays in one place.
//
// Args: <imports.csv>  (default: work/imports-eboot.csv)
//@category PSVita

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.DataType;
import ghidra.program.model.data.DataTypeManager;
import ghidra.program.model.data.FunctionDefinition;
import ghidra.program.model.data.ParameterDefinition;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Parameter;
import ghidra.program.model.listing.ParameterImpl;
import ghidra.program.model.listing.Variable;
import ghidra.program.model.symbol.SourceType;

public class VitaApplyImportPrototypes extends GhidraScript {

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	/** True when the function's signature already equals the prototype. */
	private static boolean matches(Function f, FunctionDefinition fd, List<Variable> vars) {
		if (f.getSignatureSource() != SourceType.USER_DEFINED
				|| f.hasVarArgs() != fd.hasVarArgs()
				|| f.getParameterCount() != vars.size()) {
			return false;
		}
		if (!f.getReturnType().isEquivalent(fd.getReturnType())) {
			return false;
		}
		Parameter[] have = f.getParameters();
		for (int i = 0; i < have.length; i++) {
			Variable want = vars.get(i);
			if (!have[i].getDataType().isEquivalent(want.getDataType())) {
				return false;
			}
			// A struct-returning prototype gets a hidden return-storage pointer
			// whose name Ghidra assigns itself (`__return_storage_ptr__`), so
			// only compare names for the parameters the C declaration named.
			if (!want.getName().startsWith("__")
					&& !have[i].getName().equals(want.getName())) {
				return false;
			}
		}
		return true;
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		String csv = args.length > 0 ? args[0] : "work/imports-eboot.csv";
		File file = new File(csv);
		if (!file.isFile()) {
			printerr("not a file: " + file.getAbsolutePath());
			return;
		}

		DataTypeManager dtm = currentProgram.getDataTypeManager();

		// CParser files the declarations it parses under its own category, so a
		// name lookup by path would miss them; index by plain name instead.
		Map<String, FunctionDefinition> prototypes = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
		Iterator<DataType> all = dtm.getAllDataTypes();
		while (all.hasNext()) {
			DataType dt = all.next();
			if (dt instanceof FunctionDefinition) {
				prototypes.put(dt.getName(), (FunctionDefinition) dt);
			}
		}
		println("SDK prototypes available: " + prototypes.size());

		int applied = 0, alreadyTyped = 0, noPrototype = 0, noFunction = 0, failed = 0;
		List<String> missing = new ArrayList<>();
		List<String> changed = new ArrayList<>();

		try (BufferedReader in = new BufferedReader(new FileReader(file))) {
			String line = in.readLine(); // header
			while ((line = in.readLine()) != null) {
				String[] cols = line.split(",", -1);
				if (cols.length < 8) {
					continue;
				}
				String name = cols[4].trim();
				String addrText = cols[7].trim();
				if (name.isEmpty() || addrText.isEmpty()) {
					continue;
				}

				long va;
				try {
					va = Long.decode(addrText);
				}
				catch (NumberFormatException e) {
					continue;
				}

				Function f = getFunctionAt(addr(va));
				if (f == null) {
					noFunction++;
					missing.add(name + " (no function at " + addrText + ")");
					continue;
				}

				FunctionDefinition fd = prototypes.get(name);
				if (fd == null) {
					noPrototype++;
					continue;
				}

				ParameterDefinition[] pdefs = fd.getArguments();
				List<Variable> vars = new ArrayList<>(pdefs.length);
				Set<String> used = new HashSet<>();
				for (int i = 0; i < pdefs.length; i++) {
					ParameterDefinition pdef = pdefs[i];
					// A prototype whose C declaration used a qualifier without a
					// parameter name can carry the same placeholder name on several
					// parameters (`void *restrict, const void *restrict`), and
					// Ghidra rejects duplicates.
					String pname = pdef.getName();
					if (pname == null || pname.isBlank() || !used.add(pname)) {
						pname = "param_" + (i + 1);
						used.add(pname);
					}
					vars.add(new ParameterImpl(pname, pdef.getDataType(), currentProgram));
				}

				// Re-running this script must be a no-op, but a signature that only
				// *looks* applied has to be repaired rather than trusted: an
				// application that threw midway leaves the return type set and the
				// parameters missing under a USER_DEFINED source, and an earlier
				// pipeline could have imported placeholder parameter names.
				if (matches(f, fd, vars)) {
					alreadyTyped++;
					continue;
				}

				try {
					// varargs first: setting it afterwards discards the parameters
					// that were just assigned.
					f.setVarArgs(fd.hasVarArgs());
					f.setReturnType(fd.getReturnType(), SourceType.USER_DEFINED);
					f.replaceParameters(vars, Function.FunctionUpdateType.DYNAMIC_STORAGE_ALL_PARAMS,
						true, SourceType.USER_DEFINED);
					f.setSignatureSource(SourceType.USER_DEFINED);
					applied++;
					if (changed.size() < 20) {
						changed.add(name + " -> " + f.getSignature().toString());
					}
				}
				catch (Exception e) {
					failed++;
					missing.add("FAILED " + name + ": " + e.getClass().getSimpleName()
						+ ": " + e.getMessage());
				}
			}
		}

		println("=== VitaApplyImportPrototypes: " + currentProgram.getName() + " ===");
		println("csv: " + file);
		println("prototypes applied : " + applied);
		println("already user-typed : " + alreadyTyped);
		println("no SDK prototype   : " + noPrototype);
		println("no function at addr: " + noFunction);
		println("failed             : " + failed);
		if (!changed.isEmpty()) {
			println("applied:");
			for (String c : changed) {
				println("    " + c);
			}
		}
		if (!missing.isEmpty()) {
			println("notes (" + missing.size() + "):");
			for (int i = 0; i < Math.min(20, missing.size()); i++) {
				println("    " + missing.get(i));
			}
			if (missing.size() > 20) {
				println("    ... " + (missing.size() - 20) + " more");
			}
		}
	}
}
