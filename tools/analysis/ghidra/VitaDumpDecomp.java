// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

// Dumps Ghidra's typed C pseudocode for the functions Phase 2 works on, as the side-by-side
// reference for hand-written semantic C (src/overlays/) and for reading the game's code.
//
// The recompiler's inventory is data/callgraph/functions.csv: one row per function the walk can
// reach, including the 26,242 SYN_* functions the census never created (callgraph-5-outside-
// census). Ghidra only knows the 11,822 the census produced, so this script also *creates* the
// synthetic functions that the selection needs - disassembling at the address first, with the
// Thumb/ARM mode the CSV records - and then decompiles through DecompInterface.
//
// Which functions (the selection is deliberately about the *draw path and the executed code*, not
// the whole image - decompiling 26k unexecuted gap components would cost a night and answer
// nothing):
//
//   1. executed_calls > 0                       - the 20M-block dynamic trace ran it;
//   2. category is Game_W2048 or WWS_SDK         - attributed to the game or the engine;
//   3. it reaches a sceGxm*/SceGxm* import through call edges (transitive) - the GXM layer itself
//      and every function that hands it work. This is what makes the dump useful for the renderer
//      anomalies: a mesh builder two calls above `sceGxmSetVertexProgram` is in, with its
//      parameters typed by the header import;
//   4. -all-census adds every census (non-SYN_*) function, for a whole-game read.
//
// Import stubs are *excluded*: their pseudocode is a jump, their prototype is what matters and
// VitaApplyImportPrototypes.java already applied it. Including them would also make any grep for
// "SceGxm" in the output succeed for the wrong reason.
//
// Args: <functions.csv> <edges.csv> <outdir> [-all-census] [-no-create] [-limit N]
//       [-timeout S] [-progress N]
//@category PSVita

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.PrintWriter;
import java.math.BigInteger;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSet;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.ContextChangeException;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;

public class VitaDumpDecomp extends GhidraScript {

	/** One row of data/callgraph/functions.csv. */
	static class Row {
		long entry;
		String addr;          // "0x81022496", as printed
		String name;
		String hash;
		String mode;          // "thumb" | "t" | "arm"
		long size;
		long blocks;
		String category;
		long executedCalls;
	}

	/** CSV splitter that keeps quoted fields together ("int f(int a, int b)"). */
	private static List<String> splitCsv(String line) {
		List<String> out = new ArrayList<>();
		StringBuilder field = new StringBuilder();
		boolean quoted = false;
		for (int i = 0; i < line.length(); i++) {
			char c = line.charAt(i);
			if (quoted) {
				if (c == '"') {
					if (i + 1 < line.length() && line.charAt(i + 1) == '"') {
						field.append('"');
						i++;
					}
					else {
						quoted = false;
					}
				}
				else {
					field.append(c);
				}
			}
			else if (c == '"') {
				quoted = true;
			}
			else if (c == ',') {
				out.add(field.toString());
				field.setLength(0);
			}
			else {
				field.append(c);
			}
		}
		out.add(field.toString());
		return out;
	}

	private static String quote(String text) {
		return "\"" + text.replace("\"", "\"\"") + "\"";
	}

	private static long parseAddr(String text) {
		String t = text.trim();
		if (t.startsWith("0x") || t.startsWith("0X")) {
			return Long.parseUnsignedLong(t.substring(2), 16);
		}
		return Long.parseUnsignedLong(t, 16);
	}

	private Address addr(long value) {
		return currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(value);
	}

	private static String statusKey(String status) {
		int dot = status.indexOf(':');
		return dot < 0 ? status : status.substring(0, dot);
	}

	@Override
	public void run() throws Exception {
		String[] args = getScriptArgs();
		if (args.length < 3) {
			printerr("usage: VitaDumpDecomp.java <functions.csv> <edges.csv> <outdir> "
				+ "[-all-census] [-no-create] [-limit N] [-timeout S] [-progress N]");
			return;
		}
		File functionsCsv = new File(args[0]);
		File edgesCsv = new File(args[1]);
		File outDir = new File(args[2]);
		boolean allCensus = false;
		boolean noCreate = false;
		int limit = 0;
		int timeout = 60;
		int progressEvery = 250;
		for (int i = 3; i < args.length; i++) {
			switch (args[i]) {
				case "-all-census": allCensus = true; break;
				case "-no-create": noCreate = true; break;
				case "-limit":
					if (i + 1 < args.length) {
						limit = Integer.parseInt(args[++i]);
					}
					break;
				case "-timeout":
					if (i + 1 < args.length) {
						timeout = Integer.parseInt(args[++i]);
					}
					break;
				case "-progress":
					if (i + 1 < args.length) {
						progressEvery = Integer.parseInt(args[++i]);
					}
					break;
				default:
					printerr("unknown option " + args[i]);
					return;
			}
		}
		if (!outDir.isDirectory() && !outDir.mkdirs()) {
			printerr("cannot create " + outDir);
			return;
		}

		// ---------------------------------------------------------------- the inventory
		Map<String, Row> rows = new LinkedHashMap<>();
		try (BufferedReader in = new BufferedReader(new FileReader(functionsCsv))) {
			String header = in.readLine();
			if (header == null) {
				printerr("empty " + functionsCsv);
				return;
			}
			List<String> columns = splitCsv(header);
			int atAddr = columns.indexOf("entry_addr");
			int atName = columns.indexOf("name");
			int atHash = columns.indexOf("fn_hash");
			int atMode = columns.indexOf("mode");
			int atSize = columns.indexOf("size");
			int atBlocks = columns.indexOf("block_count");
			int atCategory = columns.indexOf("category");
			int atExecuted = columns.indexOf("executed_calls");
			if (atAddr < 0 || atName < 0 || atMode < 0 || atCategory < 0 || atExecuted < 0) {
				printerr("unexpected columns in " + functionsCsv + ": " + header);
				return;
			}
			String line;
			while ((line = in.readLine()) != null) {
				if (line.isEmpty()) {
					continue;
				}
				List<String> f = splitCsv(line);
				Row row = new Row();
				row.addr = f.get(atAddr).toLowerCase();
				row.entry = parseAddr(f.get(atAddr));
				row.name = f.get(atName);
				row.hash = atHash >= 0 ? f.get(atHash) : "";
				row.mode = f.get(atMode);
				row.size = atSize >= 0 ? Long.parseLong(f.get(atSize)) : 0;
				row.blocks = atBlocks >= 0 ? Long.parseLong(f.get(atBlocks)) : 0;
				row.category = f.get(atCategory);
				row.executedCalls = Long.parseLong(f.get(atExecuted));
				rows.put(row.addr, row);
			}
		}
		if (rows.isEmpty()) {
			printerr("no rows in " + functionsCsv);
			return;
		}

		// ------------------------------------------------- the functions that reach the GXM layer
		// Seeded from the callers of every sceGxm*/SceGxm* import, then closed upwards over the
		// caller relation: "which functions hand GXM its work" is a transitive question, and one
		// hop is not enough (a mesh builder calls a method that calls sceGxmSetVertexProgram).
		Map<String, Set<String>> callers = new HashMap<>();
		Set<String> gxmCallers = new HashSet<>();
		try (BufferedReader in = new BufferedReader(new FileReader(edgesCsv))) {
			String header = in.readLine();
			if (header == null) {
				printerr("empty " + edgesCsv);
				return;
			}
			List<String> columns = splitCsv(header);
			int atCaller = columns.indexOf("caller_addr");
			int atTarget = columns.indexOf("target_addr");
			int atTargetName = columns.indexOf("target_name");
			if (atCaller < 0 || atTarget < 0) {
				printerr("unexpected columns in " + edgesCsv + ": " + header);
				return;
			}
			String line;
			while ((line = in.readLine()) != null) {
				if (line.isEmpty()) {
					continue;
				}
				List<String> f = splitCsv(line);
				String caller = f.get(atCaller).toLowerCase();
				String target = f.get(atTarget).toLowerCase();
				callers.computeIfAbsent(target, k -> new HashSet<>()).add(caller);
				if (atTargetName >= 0) {
					String targetName = f.get(atTargetName).toLowerCase();
					if (targetName.startsWith("scegxm")) {
						gxmCallers.add(caller);
					}
				}
			}
		}
		Set<String> gxmRelated = new HashSet<>(gxmCallers);
		Deque<String> queue = new ArrayDeque<>(gxmCallers);
		while (!queue.isEmpty()) {
			String current = queue.poll();
			Set<String> up = callers.get(current);
			if (up == null) {
				continue;
			}
			for (String caller : up) {
				if (gxmRelated.add(caller)) {
					queue.add(caller);
				}
			}
		}

		// ------------------------------------------------------------------------- selection
		Map<Long, Row> selected = new TreeMap<>();
		int skippedStubs = 0;
		for (Row row : rows.values()) {
			if (row.category.equals("Import_Stub")) {
				skippedStubs++;
				continue;
			}
			final boolean synthetic = row.name.startsWith("SYN_");
			final boolean want = row.executedCalls > 0
				|| row.category.equals("Game_W2048")
				|| row.category.equals("WWS_SDK")
				|| gxmRelated.contains(row.addr)
				|| (allCensus && !synthetic);
			if (want) {
				selected.put(row.entry, row);
			}
		}
		println("=== VitaDumpDecomp: " + currentProgram.getName() + " ===");
		println("inventory        : " + rows.size() + " functions (" + skippedStubs
			+ " import stubs excluded)");
		println("GXM-related      : " + gxmRelated.size() + " functions reach a sceGxm* import");
		println("selected         : " + selected.size()
			+ (allCensus ? " (with -all-census)" : ""));
		if (limit > 0 && selected.size() > limit) {
			Map<Long, Row> trimmed = new TreeMap<>();
			for (Map.Entry<Long, Row> e : selected.entrySet()) {
				if (trimmed.size() >= limit) {
					break;
				}
				trimmed.put(e.getKey(), e.getValue());
			}
			selected = trimmed;
			println("limit            : dumping only the first " + limit);
		}

		// ------------------------------------------------------------------------- decompile
		DecompInterface decomp = new DecompInterface();
		decomp.toggleCCode(true);
		decomp.toggleSyntaxTree(false);
		decomp.openProgram(currentProgram);

		final Register tmode = currentProgram.getRegister("TMode");
		File indexFile = new File(outDir, "index.csv");
		Map<String, Integer> counts = new TreeMap<>();
		int done = 0;
		try (PrintWriter index = new PrintWriter(indexFile)) {
			index.println("entry_addr,name,signature,file,status");
			for (Row row : selected.values()) {
				if (monitor.isCancelled()) {
					println("cancelled at " + row.addr);
					break;
				}
				final Address at = addr(row.entry);
				Function f = getFunctionAt(at);
				String status;
				if (f == null) {
					if (noCreate) {
						status = "no-function";
					}
					else {
						status = create(row, at, tmode);
						f = getFunctionAt(at);
						if (f == null) {
							status = status + ":not-created";
						}
					}
				}
				else {
					status = "existing";
				}
				if (f == null) {
					counts.merge(statusKey(status), 1, Integer::sum);
					index.println(row.addr + "," + row.name + ",,," + quote(status));
					continue;
				}
				String body;
				DecompileResults res = decomp.decompileFunction(f, timeout, monitor);
				if (res != null && res.decompileCompleted()
					&& res.getDecompiledFunction() != null) {
					body = res.getDecompiledFunction().getC();
					status = status + ":ok";
				}
				else {
					body = "// decompilation failed: "
						+ (res == null ? "no result" : res.getErrorMessage());
					status = status + ":decompile-failed";
				}
				String file = row.addr + ".c";
				// The recompiler's own numbers go in the header, so a reading of the pseudocode
				// can be checked against the walk without a second lookup.
				try (PrintWriter out = new PrintWriter(new File(outDir, file))) {
					out.println("// " + row.name + " @ " + row.addr
						+ "  mode=" + row.mode + "  size=" + row.size
						+ "  blocks=" + row.blocks);
					out.println("// fn_hash=" + row.hash + "  category=" + row.category
						+ "  executed_calls=" + row.executedCalls);
					out.println("// ghidra: " + f.getName() + "  " + f.getSignature()
						+ "  body=" + f.getBody().getNumAddresses() + " bytes");
					out.println("// status: " + status
						+ "   (generated by tools/analysis/ghidra/VitaDumpDecomp.java)");
					out.println(body);
				}
				counts.merge(statusKey(status), 1, Integer::sum);
				index.println(row.addr + "," + row.name + "," + quote(f.getSignature().toString()) + ","
					+ quote(file) + "," + quote(status));
				done++;
				if (progressEvery > 0 && done % progressEvery == 0) {
					println("  " + done + " / " + selected.size() + " (" + row.addr + ")");
				}
			}
		}
		decomp.dispose();

		println("--- status -------------------------------------------");
		for (Map.Entry<String, Integer> e : counts.entrySet()) {
			println(String.format("  %-18s %6d", e.getKey(), e.getValue()));
		}
		println("index: " + indexFile.getPath());
	}

	/** Any function whose body intersects the range (the walk's own extents never overlap). */
	private List<Function> functionsIn(AddressSet range) {
		List<Function> found = new ArrayList<>();
		FunctionIterator it = currentProgram.getFunctionManager().getFunctions(range, true);
		while (it.hasNext()) {
			Function f = it.next();
			if (f.getBody().intersects(range)) {
				found.add(f);
			}
		}
		return found;
	}

	/** Creates the function at the walk's entry, with the walk's own extent as its body.
	 *
	 * The body has to be *forced*: createFunction follows the flow it finds, and in a gap where
	 * the walk's components are 24-byte stubs it happily grows one 14-byte function over the
	 * next sixty (measured: SYN_81016226, 14 bytes and 1 block, swallowed 0x81016234-0x81016798).
	 * So the range is cleared, decoded in the walk's mode, and then trimmed back to
	 * [entry, entry + size - 1] - which is also exactly what the emitter's block attribution
	 * believes that function owns.
	 *
	 * A range that another function already owns is never touched: creating a function inside one
	 * would damage it, and the honest answer is that Ghidra already has that code under a
	 * different entry (`overlaps-` / `inside-` in the report). */
	private String create(Row row, Address at, Register tmode) {
		// The entry sitting inside another function's body is the case a stale run leaves behind,
		// and the range iterator below does not report it (it reports functions whose *entry* is
		// in the set), so both checks are needed.
		final Function containing = getFunctionContaining(at);
		if (containing != null) {
			return "inside-" + containing.getName();
		}
		final long size = Math.max(row.size, 1);
		final Address end = at.add(size - 1);
		final AddressSet range = new AddressSet(at, end);
		for (Function other : functionsIn(range)) {
			return (other.getEntryPoint().equals(at) ? "already-" : "overlaps-")
				+ other.getName();
		}
		try {
			clearListing(at, end);
		}
		catch (Exception e) {
			return "clear-failed:" + e.getMessage().replace(',', ' ');
		}
		if (tmode != null) {
			final BigInteger want = row.mode.startsWith("t") ? BigInteger.ONE : BigInteger.ZERO;
			try {
				currentProgram.getProgramContext().setValue(tmode, at, end, want);
			}
			catch (ContextChangeException e) {
				return "context-failed:" + e.getMessage().replace(',', ' ');
			}
		}
		// Disassemble exactly the walk's extent in the walk's mode: followFlow off, because
		// following the flow is what grew one 14-byte function over its sixty neighbours.
		DisassembleCommand decode = new DisassembleCommand(range, null, false);
		decode.applyTo(currentProgram, monitor);
		if (getInstructionAt(at) == null) {
			return "no-disassembly";
		}
		Function created;
		try {
			created = createFunction(at, row.name);
		}
		catch (Exception e) {
			return "create-failed:" + e.getMessage().replace(',', ' ');
		}
		if (created == null) {
			return "create-failed";
		}
		try {
			created.setBody(range);
		}
		catch (Exception e) {
			return "body-failed:" + e.getMessage().replace(',', ' ');
		}
		return "created";
	}
}
