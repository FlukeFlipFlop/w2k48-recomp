// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Runs VitaLoader Redux's "NID Resolution" analyzer on the loaded program.
//
// The analyzer is not enabled by default, so headless auto-analysis skips it;
// this post-script invokes it directly. The database comes from the
// VLR_DATABASE_PATH environment variable (file or directory of YAML files).
//
// Args: [sample_count]
//@category PSVita

import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.app.util.importer.MessageLog;
import ghidra.program.model.listing.Program;
import ghidra.program.model.symbol.SourceType;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;
import vitaloaderredux.analyzer.NIDAnalyzer;

public class VitaRunNID extends GhidraScript {

	private static final String[] SYSTEMATIC_PREFIXES =
		{ "FUN_", "LAB_", "DAT_", "UNK_", "SUB_", "thunk_FUN_", "Ordinal_" };

	private static boolean isSystematic(String name) {
		for (String p : SYSTEMATIC_PREFIXES) {
			if (name.startsWith(p)) {
				return true;
			}
		}
		return false;
	}

	private static int[] countSymbols(Program program) {
		int named = 0, total = 0, analyzer = 0;
		SymbolTable table = program.getSymbolTable();
		SymbolIterator it = table.getAllSymbols(true);
		while (it.hasNext()) {
			Symbol s = it.next();
			total++;
			if (!isSystematic(s.getName())) {
				named++;
			}
			if (s.getSource() == SourceType.ANALYSIS || s.getSource() == SourceType.IMPORTED) {
				analyzer++;
			}
		}
		return new int[] { total, named, analyzer };
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		int samples = args.length > 0 ? Integer.parseInt(args[0]) : 10;

		int[] before = countSymbols(currentProgram);

		NIDAnalyzer analyzer = new NIDAnalyzer();
		MessageLog log = new MessageLog();
		boolean ok = analyzer.added(currentProgram, currentProgram.getMemory(), monitor, log);

		int[] after = countSymbols(currentProgram);

		println("=== VitaRunNID ===");
		println("analyzer returned : " + ok);
		println("symbols total     : " + before[0] + " -> " + after[0]);
		println("non-systematic    : " + before[1] + " -> " + after[1]);
		println("analyzer/imported : " + before[2] + " -> " + after[2]);

		String messages = log.toString().trim();
		if (!messages.isEmpty()) {
			println("--- analyzer log ---");
			for (String line : messages.split("\n")) {
				println("  " + line);
			}
		}

		int shown = 0;
		SymbolIterator it = currentProgram.getSymbolTable().getAllSymbols(true);
		println("--- sample resolved names ---");
		while (it.hasNext() && shown < samples) {
			Symbol s = it.next();
			String name = s.getName();
			if (!isSystematic(name) && (name.startsWith("sce") || name.startsWith("_sce")
					|| name.startsWith("__sce") || name.startsWith("_"))) {
				println("  " + s.getAddress() + "  " + name);
				shown++;
			}
		}
	}
}
