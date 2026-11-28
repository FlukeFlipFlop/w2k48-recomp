// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Imports the vitasdk C headers into a Ghidra program's data type manager.
//
// This fills the gap left by VitaLoader Redux: Redux defines the Vita *metadata*
// structures (sceModuleInfo_prx2arm, SceProcessParam, kernel library tables,
// libc params), but nothing for the game-level SDK structures. Without them the
// decompiler renders every sceGxm*/SceCtrl* argument as an untyped offset.
//
// Feed it the declaration-only translation unit produced by
// vita_headers_to_ghidra.sh (private companion). That script exists because CParser parses
// declarations only: an inline definition anywhere in the input aborts the whole
// parse.
//
// Two things CParser will not do for you, both of which Ghidra's "Parse C Source"
// GUI action does afterwards:
//   * it never writes to the data type manager, so the parser's type tables have
//     to be added explicitly;
//   * it aborts the entire input on the first declaration it cannot parse, so the
//     file is parsed as one piece first (which resolves cross-references) and
//     only falls back to bisecting batches if that fails.
//
// Types land in the program's own data type manager, so pass analyzeHeadless
// -commit to keep them in the project.
//
// Args: <preprocessed.h> [-replace] [-adopt <address> ...]
//   -replace  delete the program's existing function prototypes first. CParser
//             resolves a declaration against the data type manager and reuses an
//             existing same-named type instead of rebuilding it, so a prototype
//             imported by an earlier, buggier version of the pipeline survives a
//             re-import untouched; this is what clears them.
//   -adopt    report the type applied at these addresses (e.g. 0x813F4250) so the
//             effect of the import can be spot-checked
//@category PSVita

import java.io.File;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;

import ghidra.app.script.GhidraScript;
import ghidra.app.util.cparser.C.CParser;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.DataType;
import ghidra.program.model.data.DataTypeConflictHandler;
import ghidra.program.model.data.DataTypeManager;
import ghidra.program.model.data.Structure;
import ghidra.program.model.listing.Data;

public class VitaParseCHeaders extends GhidraScript {

	/** Declarations per CParser call in the fallback path. */
	private static final int BATCH = 100;

	private final List<String> failures = new ArrayList<>();
	private int parsed = 0, committed = 0;

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	private static int[] counts(DataTypeManager dtm) {
		int total = 0, structs = 0, unions = 0, enums = 0, funcdefs = 0;
		java.util.Iterator<DataType> it = dtm.getAllDataTypes();
		while (it.hasNext()) {
			DataType dt = it.next();
			total++;
			if (dt instanceof Structure) {
				structs++;
			}
			else if (dt instanceof ghidra.program.model.data.Union) {
				unions++;
			}
			else if (dt instanceof ghidra.program.model.data.Enum) {
				enums++;
			}
			else if (dt instanceof ghidra.program.model.data.FunctionDefinition) {
				funcdefs++;
			}
		}
		return new int[] { total, structs, unions, enums, funcdefs };
	}

	/**
	 * Splits a declaration list on ';' at brace depth zero. Struct, union and enum
	 * bodies never contain a depth-zero ';', so this yields whole declarations.
	 */
	private static List<String> splitDeclarations(String text) {
		List<String> out = new ArrayList<>();
		int depth = 0, start = 0;
		for (int i = 0; i < text.length(); i++) {
			char c = text.charAt(i);
			if (c == '{') {
				depth++;
			}
			else if (c == '}') {
				depth--;
			}
			else if (c == ';' && depth == 0) {
				String decl = text.substring(start, i + 1).trim();
				if (decl.length() > 1) {
					out.add(decl);
				}
				start = i + 1;
			}
		}
		String tail = text.substring(start).trim();
		if (!tail.isEmpty()) {
			out.add(tail);
		}
		return out;
	}

	/**
	 * Copies a completed parse into the data type manager. Enums and typedefs go in
	 * first, then composites twice: a struct may embed another struct that is only
	 * added later in the same map, and the second pass replaces the unresolved
	 * placeholder that the first pass left behind.
	 *
	 * getDeclarations() is NOT enough for the typedefs: it omits plain ones
	 * (`typedef unsigned int __uint32_t;`), so a later batch that refers to such a
	 * name fails with "Undefined data type". getTypes() carries the full table.
	 *
	 * An existing same-named type is removed before the new one is added, rather
	 * than relying on REPLACE_HANDLER: the handler leaves the old definition in
	 * place when the new one is not considered an update, which silently keeps a
	 * stale prototype from an earlier, buggier run of the preprocessor step.
	 */
	private int commit(CParser parser, DataTypeManager dtm) {
		int n = 0;
		List<Map<String, DataType>> passes = new ArrayList<>();
		passes.add(parser.getEnums());
		passes.add(parser.getTypes());
		passes.add(parser.getComposites());
		passes.add(parser.getComposites());
		passes.add(parser.getFunctions());
		LinkedHashSet<DataType> seen = new LinkedHashSet<>();
		for (Map<String, DataType> pass : passes) {
			for (DataType dt : pass.values()) {
				if (dt == null || dt instanceof ghidra.program.model.data.BadDataType) {
					continue;
				}
				try {
					dtm.addDataType(dt, DataTypeConflictHandler.REPLACE_HANDLER);
					if (seen.add(dt)) {
						n++;
					}
				}
				catch (Exception e) {
					failures.add("commit " + dt.getName() + ": " + e);
				}
			}
		}
		committed += n;
		return n;
	}

	private String parseOne(String text, DataTypeManager dtm) throws Exception {
		CParser parser = new CParser(dtm);
		parser.setMonitor(monitor);
		parser.parse(text);
		commit(parser, dtm);
		return parser.getParseMessages();
	}

	/**
	 * Parses [from, to). On failure the range is halved and retried, so one bad
	 * declaration only costs its own two halves; a failing single declaration is
	 * recorded and skipped.
	 */
	private void parseRange(List<String> decls, int from, int to, DataTypeManager dtm) {
		if (from >= to) {
			return;
		}
		StringBuilder sb = new StringBuilder();
		for (int i = from; i < to; i++) {
			sb.append(decls.get(i)).append('\n');
		}
		try {
			parseOne(sb.toString(), dtm);
			parsed += to - from;
			return;
		}
		catch (Exception e) {
			if (to - from == 1) {
				StringWriter sw = new StringWriter();
				e.printStackTrace(new PrintWriter(sw));
				failures.add(sw.toString().split("\n")[0] + "  <<< "
					+ decls.get(from).replace('\n', ' '));
				return;
			}
			int mid = from + (to - from) / 2;
			parseRange(decls, from, mid, dtm);
			parseRange(decls, mid, to, dtm);
		}
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length == 0) {
			printerr("usage: VitaParseCHeaders.java <preprocessed.h> [-adopt addr ...]");
			return;
		}

		File header = new File(args[0]);
		if (!header.isFile()) {
			printerr("not a file: " + header);
			return;
		}

		int adoptFrom = Integer.MAX_VALUE;
		boolean replace = false;
		for (int i = 1; i < args.length; i++) {
			if ("-replace".equals(args[i])) {
				replace = true;
			}
			else if ("-adopt".equals(args[i])) {
				adoptFrom = i + 1;
			}
		}

		DataTypeManager dtm = currentProgram.getDataTypeManager();
		if (replace) {
			List<DataType> stale = new ArrayList<>();
			java.util.Iterator<DataType> walk = dtm.getAllDataTypes();
			while (walk.hasNext()) {
				DataType dt = walk.next();
				if (dt instanceof ghidra.program.model.data.FunctionDefinition) {
					stale.add(dt);
				}
			}
			int removed = 0;
			for (DataType dt : stale) {
				try {
					dtm.remove(dt, monitor);
					removed++;
				}
				catch (Exception e) {
					printerr("cannot remove " + dt.getPathName() + ": " + e);
				}
			}
			println("cleared existing prototypes: " + removed);
		}

		int[] before = counts(dtm);
		println("=== VitaParseCHeaders: " + currentProgram.getName() + " ===");
		println("header: " + header);
		println("before: " + before[0] + " types (" + before[1] + " structs, "
			+ before[3] + " enums, " + before[4] + " funcdefs)");

		String text = new String(Files.readAllBytes(header.toPath()), StandardCharsets.UTF_8);
		List<String> decls = splitDeclarations(text);
		println("declarations found: " + decls.size());

		long t0 = System.currentTimeMillis();
		String wholeFileMessages = null;
		try {
			// One piece, so every forward reference resolves inside the parser.
			wholeFileMessages = parseOne(text, dtm);
			parsed = decls.size();
			println("whole-file parse: succeeded");
		}
		catch (Exception e) {
			println("whole-file parse failed (" + e.getMessage() + "); bisecting");
			if (wholeFileMessages != null) {
				for (String l : wholeFileMessages.split("\n")) {
					println("    " + l);
				}
			}
			for (int from = 0; from < decls.size(); from += BATCH) {
				parseRange(decls, from, Math.min(from + BATCH, decls.size()), dtm);
			}
		}
		long ms = System.currentTimeMillis() - t0;

		println("declarations parsed: " + parsed + "/" + decls.size() + "  (" + ms + " ms)");
		println("types committed    : " + committed);
		if (!failures.isEmpty()) {
			println("problems (" + failures.size() + "):");
			for (int i = 0; i < Math.min(20, failures.size()); i++) {
				println("    " + failures.get(i));
			}
			if (failures.size() > 20) {
				println("    ... " + (failures.size() - 20) + " more");
			}
		}

		int[] after = counts(dtm);
		println("after : " + after[0] + " types (" + after[1] + " structs, "
			+ after[3] + " enums, " + after[4] + " funcdefs)");
		println("delta : +" + (after[1] - before[1]) + " structs, +"
			+ (after[3] - before[3]) + " enums, +" + (after[4] - before[4])
			+ " funcdefs");

		for (String probe : new String[] { "SceGxmContextParams", "SceGxmScene",
				"SceCtrlData", "SceModuleInfo", "sceModuleInfo_prx2arm",
				"SceProcessParam", "SceGxmShaderPatcherParams", "SceGxmContext" }) {
			DataType found = dtm.getDataType("/" + probe);
			if (found == null) {
				found = dtm.getDataType(probe);
			}
			if (found != null) {
				int len = found.getLength();
				println(String.format("  %-26s len=%-5s path=%s", probe,
					len > 0 ? Integer.toString(len) : "n/a", found.getPathName()));
			}
			else {
				println(String.format("  %-26s MISSING", probe));
			}
		}

		if (adoptFrom < args.length) {
			for (String a : Arrays.copyOfRange(args, adoptFrom, args.length)) {
				Address at = addr(Long.decode(a));
				Data d = getDataAt(at);
				println(a + "  applied type: "
					+ (d != null ? d.getDataType().getName() + " (len " + d.getLength() + ")"
						: "(no data applied)"));
			}
		}
	}
}
