#!/usr/bin/env python3
"""Ghidra Headless offline decompilation cache for stock OPD2515 vendor .ko modules.

Maintains persistent Ghidra projects, function indexes, and decompiled C pseudo-code
under gitignored `capture/.decompile_cache/<ko_stem>-<sha256[:12]>/`, never modifying
stock `.ko` binaries or committing proprietary artifacts.

Subcommands:
  index  <ko>                         Import & analyze .ko into persistent Ghidra project + index
  show   <ko> <func> [func2 ...]      Print cached C (<100ms) or decompile on demand & cache
  batch  <ko> [funcs...] [options]    Decompile a list / --file / --all-prefix in ONE JVM launch
  find   <ko> <pattern>               Regex search function names in index.json (<50ms)
  grep   <ko> <regex>                 Regex search cached C pseudo-code (<100ms)
  status <ko>                         Show cache statistics and disk usage

Usage examples:
  python3 scripts/ko_decompile_cache.py index qca_cld3_wcn7750.ko
  python3 scripts/ko_decompile_cache.py show  qca_cld3_wcn7750.ko send_stats_request_cmd_tlv
  python3 scripts/ko_decompile_cache.py batch qca_cld3_wcn7750.ko --all-prefix send_stats
  python3 scripts/ko_decompile_cache.py batch qca_cld3_wcn7750.ko --file funcs.txt
  python3 scripts/ko_decompile_cache.py find  qca_cld3_wcn7750.ko "pdev_stats|temperature"
  python3 scripts/ko_decompile_cache.py grep  qca_cld3_wcn7750.ko "0x8f0014|0x16001"
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
CACHE_ROOT = ROOT / "capture" / ".decompile_cache"
SCRIPTS_DIR = CACHE_ROOT / "_ghidra_scripts"
STAT_CACHE_FILE = CACHE_ROOT / "_stat_cache.json"
INDEX_SCHEMA_VERSION = 1

# AArch64 ELF relocation types relevant to call/branch/symbol verification
R_AARCH64_CALL26 = 283
R_AARCH64_JUMP26 = 282
R_AARCH64_ADR_PREL_PG_HI21 = 275
R_AARCH64_ADD_ABS_LO12_NC = 277
R_AARCH64_LDST8_ABS_LO12_NC = 278
R_AARCH64_LDST16_ABS_LO12_NC = 284
R_AARCH64_LDST32_ABS_LO12_NC = 285
R_AARCH64_LDST64_ABS_LO12_NC = 286
R_AARCH64_LDST128_ABS_LO12_NC = 299

SHT_SYMTAB = 2
SHT_RELA = 4
STT_FUNC = 2
SHN_UNDEF = 0
SHN_LORESERVE = 0xFF00


# ---------------------------------------------------------------------------
# Embedded Ghidra Headless Java scripts (auto-synced to capture/.decompile_cache/_ghidra_scripts)
# ---------------------------------------------------------------------------

KO_PRE_ANALYSIS_JAVA = r"""
import ghidra.app.script.GhidraScript;
import ghidra.framework.options.Options;
import ghidra.program.model.listing.Program;

public class KoPreAnalysis extends GhidraScript {
    private void setOpt(Options opts, String key, boolean val) {
        if (opts.contains(key)) {
            opts.setBoolean(key, val);
        }
    }

    @Override
    public void run() throws Exception {
        String mode = "fast";
        String[] args = getScriptArgs();
        if (args != null && args.length > 0 && args[0] != null && !args[0].isEmpty()) {
            mode = args[0];
        }
        Options opts = currentProgram.getOptions(Program.ANALYSIS_PROPERTIES);
        // Disable analyzers that are irrelevant or prohibitively slow on stripped Linux C .ko files
        setOpt(opts, "Demangler GNU", false);
        setOpt(opts, "DWARF", false);
        setOpt(opts, "Embedded Media", false);
        setOpt(opts, "Aggressive Instruction Finder", false);
        setOpt(opts, "Decompiler Parameter ID", false);
        if (!"full".equals(mode)) {
            // Variadic Function Signature Override alone takes ~45% of analysis time on large .ko files
            setOpt(opts, "Variadic Function Signature Override", false);
        }
        // Keep core reference, string, stack, switch, and function analyzers enabled
        setOpt(opts, "ASCII Strings", true);
        setOpt(opts, "Basic Constant Reference Analyzer", true);
        setOpt(opts, "Reference", true);
        setOpt(opts, "Subroutine References", true);
        setOpt(opts, "Stack", true);
        setOpt(opts, "Create Function", true);
        setOpt(opts, "Decompiler Switch Analysis", true);
        println("KoPreAnalysis: configured mode=" + mode);
    }
}
"""

KO_POST_INDEX_JAVA = r"""
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.reloc.*;
import ghidra.program.model.symbol.*;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;

public class KoPostIndex extends GhidraScript {

    private static String jsonEsc(String s) {
        if (s == null) return "null";
        StringBuilder sb = new StringBuilder(s.length() + 8);
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"':  sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\b': sb.append("\\b"); break;
                case '\f': sb.append("\\f"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        sb.append(String.format("\\u%04x", (int) c));
                    } else {
                        sb.append(c);
                    }
            }
        }
        sb.append('"');
        return sb.toString();
    }

    private MemoryBlock findBlockByName(Memory mem, String name) {
        MemoryBlock exact = mem.getBlock(name);
        if (exact != null) return exact;
        for (MemoryBlock b : mem.getBlocks()) {
            if (b.getName().equals(name)) return b;
        }
        return null;
    }

    private void loadElfFunctions(File elfFuncsFile, Memory mem, FunctionManager fm, int[] stats) throws Exception {
        if (!elfFuncsFile.isFile()) return;
        Map<String, MemoryBlock> blockCache = new HashMap<>();
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(elfFuncsFile), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.isEmpty()) continue;
                String[] parts = line.split("\t", -1);
                if (parts.length < 4) continue;
                String secName = parts[0];
                long offset = Long.parseUnsignedLong(parts[1], 16);
                String symName = parts[3];

                MemoryBlock blk = blockCache.computeIfAbsent(secName, k -> findBlockByName(mem, k));
                if (blk == null || !blk.isExecute()) continue;
                Address addr;
                try {
                    addr = blk.getStart().add(offset);
                } catch (Exception e) {
                    continue;
                }
                if (!blk.contains(addr)) continue;

                Function f = fm.getFunctionAt(addr);
                if (f == null) {
                    try {
                        // Disassemble if needed before creating function
                        if (getInstructionAt(addr) == null) {
                            disassemble(addr);
                        }
                        f = createFunction(addr, symName);
                        if (f != null) {
                            stats[0]++;
                        }
                    } catch (Exception ignored) {
                    }
                }
            }
        }
    }

    private int fixupFailedCallRelocs(File elfCallRelocsFile, Memory mem, SymbolTable st,
                                      ReferenceManager rm, FunctionManager fm) throws Exception {
        if (!elfCallRelocsFile.isFile()) return 0;
        int fixed = 0;
        Map<String, MemoryBlock> blockCache = new HashMap<>();
        Map<String, Address> symAddrCache = new HashMap<>();

        // Pre-index EXTERNAL block symbols and defined function symbols by name
        MemoryBlock extBlk = findBlockByName(mem, "EXTERNAL");
        SymbolIterator allSyms = st.getAllSymbols(true);
        while (allSyms.hasNext()) {
            Symbol s = allSyms.next();
            if (s.getSymbolType() == SymbolType.FUNCTION ||
                (extBlk != null && extBlk.contains(s.getAddress()))) {
                symAddrCache.putIfAbsent(s.getName(), s.getAddress());
            }
        }

        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(elfCallRelocsFile), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.isEmpty()) continue;
                String[] parts = line.split("\t", -1);
                if (parts.length < 4) continue;
                String secName = parts[0];
                long offset = Long.parseUnsignedLong(parts[1], 16);
                String relType = parts[2];
                String targetName = parts[3];

                MemoryBlock blk = blockCache.computeIfAbsent(secName, k -> findBlockByName(mem, k));
                if (blk == null) continue;
                Address insnAddr;
                try {
                    insnAddr = blk.getStart().add(offset);
                } catch (Exception e) {
                    continue;
                }
                if (!blk.contains(insnAddr)) continue;

                // Check if instruction already has a valid non-self call/jump flow reference
                Reference[] refs = rm.getReferencesFrom(insnAddr);
                boolean needsFix = true;
                for (Reference r : refs) {
                    if (r.getReferenceType().isCall() || r.getReferenceType().isJump()) {
                        Address to = r.getToAddress();
                        if (to != null && !to.equals(insnAddr) && to.getOffset() != 0) {
                            needsFix = false;
                            break;
                        }
                    }
                }
                if (!needsFix) continue;

                Address targetAddr = symAddrCache.get(targetName);
                if (targetAddr == null) continue;

                // Ensure target is a Function so decompiler renders symbol name
                if (fm.getFunctionAt(targetAddr) == null) {
                    try {
                        createFunction(targetAddr, targetName);
                    } catch (Exception ignored) {
                    }
                }
                RefType rt = "JUMP26".equals(relType) ? RefType.UNCONDITIONAL_JUMP : RefType.UNCONDITIONAL_CALL;
                rm.addMemoryReference(insnAddr, targetAddr, rt, SourceType.USER_DEFINED, 0);
                fixed++;
            }
        }
        return fixed;
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args == null || args.length < 3) {
            throw new IllegalArgumentException("Usage: KoPostIndex.java <out_json> <elf_funcs_tsv> <elf_call_relocs_tsv>");
        }
        File outJson = new File(args[0]);
        File elfFuncsTsv = new File(args[1]);
        File elfCallRelocsTsv = new File(args[2]);

        Memory mem = currentProgram.getMemory();
        FunctionManager fm = currentProgram.getFunctionManager();
        SymbolTable st = currentProgram.getSymbolTable();
        ReferenceManager rm = currentProgram.getReferenceManager();

        // 1. Audit relocation table
        RelocationTable relTable = currentProgram.getRelocationTable();
        int totalRelocs = 0;
        int failedRelocs = 0;
        List<String> sampleFailures = new ArrayList<>();
        Iterator<Relocation> relIt = relTable.getRelocations();
        while (relIt.hasNext()) {
            Relocation r = relIt.next();
            totalRelocs++;
            Relocation.Status status = r.getStatus();
            if (status == Relocation.Status.FAILURE || status == Relocation.Status.UNSUPPORTED) {
                failedRelocs++;
                if (sampleFailures.size() < 15) {
                    sampleFailures.add(r.getAddress() + " type=" + r.getType() +
                            " sym=" + r.getSymbolName() + " status=" + status);
                }
            }
        }

        // 2. Ensure EXTERNAL block symbols referenced as code/calls are Functions
        int extFuncsCreated = 0;
        MemoryBlock extBlk = findBlockByName(mem, "EXTERNAL");
        if (extBlk != null) {
            SymbolIterator extSyms = st.getPrimarySymbolIterator(
                    new AddressSet(extBlk.getStart(), extBlk.getEnd()), true);
            while (extSyms.hasNext()) {
                Symbol s = extSyms.next();
                if (fm.getFunctionAt(s.getAddress()) == null) {
                    // Check if any incoming reference is a call/jump
                    ReferenceIterator refsTo = rm.getReferencesTo(s.getAddress());
                    boolean isCalled = false;
                    while (refsTo.hasNext()) {
                        RefType rt = refsTo.next().getReferenceType();
                        if (rt.isCall() || rt.isJump()) {
                            isCalled = true;
                            break;
                        }
                    }
                    if (isCalled) {
                        try {
                            if (createFunction(s.getAddress(), s.getName()) != null) {
                                extFuncsCreated++;
                            }
                        } catch (Exception ignored) {
                        }
                    }
                }
            }
        }

        // 3. Create any ELF STT_FUNC symbols that Ghidra missed
        int[] missingStats = new int[]{0};
        loadElfFunctions(elfFuncsTsv, mem, fm, missingStats);

        // 4. Patch any failed/self-pointing AArch64 CALL26/JUMP26 relocations using ELF ground truth
        int relocFixupsApplied = fixupFailedCallRelocs(elfCallRelocsTsv, mem, st, rm, fm);

        // 5. Export function index to JSON
        List<Function> allFuncs = new ArrayList<>();
        FunctionIterator fIt = fm.getFunctions(true);
        while (fIt.hasNext()) {
            allFuncs.add(fIt.next());
        }
        // Sort deterministically by entry point
        allFuncs.sort(Comparator.comparing(Function::getEntryPoint));

        Map<String, Integer> nameCounts = new HashMap<>();
        Map<String, List<String>> aliases = new LinkedHashMap<>();

        // Count duplicates among non-external functions first
        for (Function f : allFuncs) {
            if (!f.isExternal()) {
                nameCounts.merge(f.getName(), 1, Integer::sum);
            }
        }

        int internalCount = 0;
        int externalCount = 0;
        Map<String, Integer> seenNames = new HashMap<>();

        File tmpOut = new File(outJson.getAbsolutePath() + ".tmp");
        try (BufferedWriter bw = new BufferedWriter(
                new OutputStreamWriter(new FileOutputStream(tmpOut), StandardCharsets.UTF_8))) {
            bw.write("{\n");
            bw.write("  \"relocations\": {\n");
            bw.write("    \"total\": " + totalRelocs + ",\n");
            bw.write("    \"failed\": " + failedRelocs + ",\n");
            bw.write("    \"fixups_applied\": " + relocFixupsApplied + ",\n");
            bw.write("    \"external_funcs_created\": " + extFuncsCreated + ",\n");
            bw.write("    \"missing_elf_funcs_created\": " + missingStats[0] + ",\n");
            bw.write("    \"sample_failures\": [");
            for (int i = 0; i < sampleFailures.size(); i++) {
                if (i > 0) bw.write(", ");
                bw.write(jsonEsc(sampleFailures.get(i)));
            }
            bw.write("]\n");
            bw.write("  },\n");

            // Emit section base addresses for offset verification
            bw.write("  \"sections\": {\n");
            MemoryBlock[] blocks = mem.getBlocks();
            boolean firstBlk = true;
            for (MemoryBlock b : blocks) {
                if (!firstBlk) bw.write(",\n");
                firstBlk = false;
                bw.write("    " + jsonEsc(b.getName()) + ": {\"start\": " +
                        jsonEsc("0x" + b.getStart().toString()) +
                        ", \"size\": " + b.getSize() +
                        ", \"exec\": " + b.isExecute() + "}");
            }
            bw.write("\n  },\n");

            bw.write("  \"functions\": {\n");
            boolean firstFunc = true;
            for (Function f : allFuncs) {
                Address ep = f.getEntryPoint();
                MemoryBlock blk = mem.getBlock(ep);
                String secName = (blk != null) ? blk.getName() : (f.isExternal() ? "EXTERNAL" : "UNKNOWN");
                boolean isExt = f.isExternal() || "EXTERNAL".equals(secName) || f.isThunk();
                long elfOff = (blk != null) ? ep.subtract(blk.getStart()) : 0L;
                long bodySize = (f.getBody() != null) ? f.getBody().getNumAddresses() : 0L;
                String baseName = f.getName();

                if (isExt) {
                    externalCount++;
                } else {
                    internalCount++;
                }

                int seen = seenNames.getOrDefault(baseName, 0);
                seenNames.put(baseName, seen + 1);
                String key;
                if (seen == 0) {
                    key = baseName;
                } else {
                    key = baseName + "@0x" + Long.toHexString(elfOff);
                    if (seenNames.containsKey(key)) {
                        key = baseName + "@" + ep.toString();
                    }
                }
                if (seen > 0 || nameCounts.getOrDefault(baseName, 0) > 1) {
                    aliases.computeIfAbsent(baseName, k -> new ArrayList<>()).add(key);
                }

                if (!firstFunc) bw.write(",\n");
                firstFunc = false;
                bw.write("    " + jsonEsc(key) + ": {");
                bw.write("\"name\": " + jsonEsc(baseName));
                bw.write(", \"address\": " + jsonEsc("0x" + ep.toString()));
                bw.write(", \"section\": " + jsonEsc(secName));
                bw.write(", \"elf_offset\": " + jsonEsc("0x" + Long.toHexString(elfOff)));
                bw.write(", \"size\": " + bodySize);
                bw.write(", \"is_external\": " + isExt);
                bw.write(", \"signature\": " + jsonEsc(f.getPrototypeString(false, false)));
                bw.write("}");
            }
            bw.write("\n  },\n");

            bw.write("  \"aliases\": {\n");
            boolean firstAlias = true;
            for (Map.Entry<String, List<String>> e : aliases.entrySet()) {
                if (e.getValue().size() <= 1) continue;
                if (!firstAlias) bw.write(",\n");
                firstAlias = false;
                bw.write("    " + jsonEsc(e.getKey()) + ": [");
                List<String> ks = e.getValue();
                for (int i = 0; i < ks.size(); i++) {
                    if (i > 0) bw.write(", ");
                    bw.write(jsonEsc(ks.get(i)));
                }
                bw.write("]");
            }
            bw.write("\n  },\n");

            bw.write("  \"counts\": {\n");
            bw.write("    \"total\": " + allFuncs.size() + ",\n");
            bw.write("    \"internal\": " + internalCount + ",\n");
            bw.write("    \"external\": " + externalCount + "\n");
            bw.write("  }\n");
            bw.write("}\n");
        }

        if (!tmpOut.renameTo(outJson)) {
            throw new IOException("Failed to rename " + tmpOut + " to " + outJson);
        }
        println("KoPostIndex: indexed total=" + allFuncs.size() +
                " internal=" + internalCount + " external=" + externalCount +
                " relocs=" + totalRelocs + " failed_relocs=" + failedRelocs +
                " fixups=" + relocFixupsApplied);
    }
}
"""

KO_DECOMPILE_JAVA = r"""
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileOptions;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.decompiler.DecompiledFunction;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;

public class KoDecompile extends GhidraScript {

    private static String jsonEsc(String s) {
        if (s == null) return "null";
        StringBuilder sb = new StringBuilder(s.length() + 8);
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"':  sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) sb.append(String.format("\\u%04x", (int) c));
                    else sb.append(c);
            }
        }
        sb.append('"');
        return sb.toString();
    }

    private static String joinNames(Collection<String> items, int maxShow) {
        if (items.isEmpty()) return "(none)";
        StringBuilder sb = new StringBuilder();
        int i = 0;
        for (String s : items) {
            if (i > 0) sb.append(", ");
            if (i >= maxShow) {
                sb.append("... (+").append(items.size() - maxShow).append(" more)");
                break;
            }
            sb.append(s);
            i++;
        }
        return sb.toString();
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args == null || args.length < 5) {
            throw new IllegalArgumentException(
                "Usage: KoDecompile.java <manifest_tsv> <summary_json> <funcs_dir> <module_name> <timeout_sec>");
        }
        File manifestFile = new File(args[0]);
        File summaryFile = new File(args[1]);
        File funcsDir = new File(args[2]);
        String moduleName = args[3];
        int timeoutSec = Integer.parseInt(args[4]);

        funcsDir.mkdirs();

        long t0 = System.currentTimeMillis();
        FunctionManager fm = currentProgram.getFunctionManager();
        SymbolTable st = currentProgram.getSymbolTable();

        DecompInterface ifc = new DecompInterface();
        DecompileOptions opts = new DecompileOptions();
        opts.grabFromProgram(currentProgram);
        ifc.setOptions(opts);
        ifc.toggleCCode(true);
        ifc.toggleSyntaxTree(true);
        ifc.setSimplificationStyle("decompile");
        if (!ifc.openProgram(currentProgram)) {
            throw new RuntimeException("DecompInterface.openProgram failed: " + ifc.getLastMessage());
        }

        int okCount = 0;
        int failCount = 0;
        List<String> failures = new ArrayList<>();

        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(manifestFile), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.isEmpty()) continue;
                // Format: key \t ghidra_addr \t section \t elf_offset \t out_filename \t elf_callees_csv
                String[] parts = line.split("\t", -1);
                if (parts.length < 5) continue;
                String key = parts[0];
                String addrStr = parts[1];
                String section = parts[2];
                String elfOff = parts[3];
                String outFileName = parts[4];
                String elfCalleesCsv = (parts.length >= 6) ? parts[5] : "";

                Function f = null;
                try {
                    String cleanHex = addrStr.startsWith("0x") || addrStr.startsWith("0X")
                            ? addrStr.substring(2) : addrStr;
                    Address addr = toAddr(Long.parseUnsignedLong(cleanHex, 16));
                    f = fm.getFunctionAt(addr);
                } catch (Exception ignored) {
                }
                if (f == null) {
                    SymbolIterator si = st.getSymbols(key);
                    while (si.hasNext()) {
                        Symbol s = si.next();
                        Function cand = fm.getFunctionAt(s.getAddress());
                        if (cand != null) {
                            f = cand;
                            break;
                        }
                    }
                }
                if (f == null) {
                    failCount++;
                    failures.add(key + ": function not found at " + addrStr);
                    continue;
                }

                DecompileResults res = ifc.decompileFunction(f, timeoutSec, monitor);
                if (res == null || !res.decompileCompleted()) {
                    failCount++;
                    String err = (res != null && res.getErrorMessage() != null)
                            ? res.getErrorMessage().trim() : "unknown decompile error";
                    failures.add(key + ": " + err);
                    continue;
                }

                DecompiledFunction df = res.getDecompiledFunction();
                String cCode = (df != null && df.getC() != null) ? df.getC() : "";
                String sig = (df != null && df.getSignature() != null && !df.getSignature().isEmpty())
                        ? df.getSignature().trim() : f.getPrototypeString(false, false);

                TreeSet<String> callers = new TreeSet<>();
                for (Function cf : f.getCallingFunctions(monitor)) {
                    callers.add(cf.getName());
                }
                TreeSet<String> callees = new TreeSet<>();
                for (Function cf : f.getCalledFunctions(monitor)) {
                    callees.add(cf.getName());
                }

                // Merge ELF ground-truth relocation callees if Ghidra missed any indirect/tail/external call
                TreeSet<String> elfMissing = new TreeSet<>();
                if (!elfCalleesCsv.isEmpty()) {
                    for (String ec : elfCalleesCsv.split(",")) {
                        if (!ec.isEmpty() && !callees.contains(ec)) {
                            elfMissing.add(ec);
                        }
                    }
                }

                long bodySize = (f.getBody() != null) ? f.getBody().getNumAddresses() : 0L;
                StringBuilder out = new StringBuilder(cCode.length() + 512);
                out.append("/*\n");
                out.append(" * Module:    ").append(moduleName).append("\n");
                out.append(" * Function:  ").append(key).append("\n");
                out.append(" * Address:   0x").append(f.getEntryPoint().toString())
                   .append(" (ELF ").append(section).append("+").append(elfOff)
                   .append(", size=").append(bodySize).append(" bytes)\n");
                out.append(" * Signature: ").append(sig).append("\n");
                out.append(" * Callers (").append(callers.size()).append("): ")
                   .append(joinNames(callers, 24)).append("\n");
                out.append(" * Callees (").append(callees.size()).append("): ")
                   .append(joinNames(callees, 32)).append("\n");
                if (!elfMissing.isEmpty()) {
                    out.append(" * ELF Reloc Extra Callees (").append(elfMissing.size()).append("): ")
                       .append(joinNames(elfMissing, 32)).append("\n");
                }
                out.append(" */\n");
                out.append(cCode);
                if (!cCode.endsWith("\n")) {
                    out.append("\n");
                }

                File outFile = new File(funcsDir, outFileName);
                File tmpFile = new File(funcsDir, outFileName + ".tmp." + ProcessHandle.current().pid());
                try (BufferedWriter bw = new BufferedWriter(
                        new OutputStreamWriter(new FileOutputStream(tmpFile), StandardCharsets.UTF_8))) {
                    bw.write(out.toString());
                }
                if (!tmpFile.renameTo(outFile)) {
                    tmpFile.delete();
                    failCount++;
                    failures.add(key + ": failed to write " + outFile.getName());
                    continue;
                }
                okCount++;
            }
        } finally {
            ifc.dispose();
        }

        long elapsedMs = System.currentTimeMillis() - t0;
        File tmpSum = new File(summaryFile.getAbsolutePath() + ".tmp");
        try (BufferedWriter bw = new BufferedWriter(
                new OutputStreamWriter(new FileOutputStream(tmpSum), StandardCharsets.UTF_8))) {
            bw.write("{\n");
            bw.write("  \"decompiled\": " + okCount + ",\n");
            bw.write("  \"failed\": " + failCount + ",\n");
            bw.write("  \"elapsed_ms\": " + elapsedMs + ",\n");
            bw.write("  \"failures\": [");
            for (int i = 0; i < failures.size(); i++) {
                if (i > 0) bw.write(", ");
                bw.write(jsonEsc(failures.get(i)));
            }
            bw.write("]\n");
            bw.write("}\n");
        }
        tmpSum.renameTo(summaryFile);
        println("KoDecompile: ok=" + okCount + " failed=" + failCount + " elapsed_ms=" + elapsedMs);
    }
}
"""


# ---------------------------------------------------------------------------
# Environment discovery: Ghidra & compatible JDK
# ---------------------------------------------------------------------------

def _is_ghidra_home(path: Path) -> Path | None:
    """Return canonical Ghidra root containing support/analyzeHeadless."""
    for cand in (path, path / "libexec"):
        ah = cand / "support" / "analyzeHeadless"
        if ah.is_file() and os.access(ah, os.X_OK):
            return cand.resolve()
    return None


def find_ghidra_home() -> Path:
    candidates: list[Path] = []
    env_home = os.environ.get("GHIDRA_HOME")
    if env_home:
        candidates.append(Path(env_home))

    which_ah = shutil.which("analyzeHeadless")
    if which_ah:
        candidates.append(Path(which_ah).resolve().parent.parent)

    candidates.extend([
        Path("/opt/homebrew/opt/ghidra/libexec"),
        Path("/opt/homebrew/opt/ghidra"),
        Path("/usr/local/opt/ghidra/libexec"),
        Path("/usr/local/opt/ghidra"),
    ])

    for base in (
        Path("/opt/homebrew/Cellar/ghidra"),
        Path("/usr/local/Cellar/ghidra"),
        Path("/Applications"),
        Path.home(),
    ):
        if base.is_dir():
            for child in sorted(base.iterdir(), reverse=True):
                if "ghidra" in child.name.lower() or base.name == "ghidra":
                    candidates.append(child)

    for c in candidates:
        res = _is_ghidra_home(c)
        if res is not None:
            return res

    sys.exit(
        "ERROR: Ghidra (analyzeHeadless) not found.\n"
        "Install via `brew install ghidra` or set GHIDRA_HOME=/path/to/ghidra."
    )


def read_ghidra_props(ghidra_home: Path) -> tuple[str, int]:
    props_file = ghidra_home / "Ghidra" / "application.properties"
    version = "unknown"
    java_min = 17
    if props_file.is_file():
        for line in props_file.read_text(errors="replace").splitlines():
            line = line.strip()
            if line.startswith("application.version="):
                version = line.split("=", 1)[1].strip()
            elif line.startswith("application.java.min="):
                try:
                    java_min = int(line.split("=", 1)[1].strip())
                except ValueError:
                    pass
    return version, java_min


def _jdk_major_version(java_home: Path) -> int | None:
    java_bin = java_home / "bin" / "java"
    if not (java_bin.is_file() and os.access(java_bin, os.X_OK)):
        return None
    # Fast path: parse `release` file (avoids spawning JVM just to check version)
    release_file = java_home / "release"
    if release_file.is_file():
        for line in release_file.read_text(errors="replace").splitlines():
            if line.startswith("JAVA_VERSION="):
                raw = line.split("=", 1)[1].strip().strip('"')
                m = re.match(r"^(\d+)", raw)
                if m:
                    return int(m.group(1))
    # Fallback: run java -version
    try:
        proc = subprocess.run(
            [str(java_bin), "-version"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=5,
            text=True,
        )
        m = re.search(r'version "(\d+)', proc.stderr + proc.stdout)
        if m:
            return int(m.group(1))
    except Exception:
        pass
    return None


def find_compatible_jdk(min_major: int) -> Path:
    candidates: list[Path] = []
    env_java = os.environ.get("JAVA_HOME")
    if env_java:
        candidates.append(Path(env_java))

    # Homebrew exact & latest JDKs first (matches `brew install ghidra`)
    for ver in (min_major, 25, 24, 23, 21, 17):
        candidates.append(Path(f"/opt/homebrew/opt/openjdk@{ver}/libexec/openjdk.jdk/Contents/Home"))
        candidates.append(Path(f"/usr/local/opt/openjdk@{ver}/libexec/openjdk.jdk/Contents/Home"))
    candidates.extend([
        Path("/opt/homebrew/opt/openjdk/libexec/openjdk.jdk/Contents/Home"),
        Path("/usr/local/opt/openjdk/libexec/openjdk.jdk/Contents/Home"),
    ])

    for jvm_dir in (
        Path("/Library/Java/JavaVirtualMachines"),
        Path.home() / "Library" / "Java" / "JavaVirtualMachines",
    ):
        if jvm_dir.is_dir():
            for d in sorted(jvm_dir.iterdir(), reverse=True):
                candidates.append(d / "Contents" / "Home")

    sdkman = Path.home() / ".sdkman" / "candidates" / "java"
    if sdkman.is_dir():
        for d in sorted(sdkman.iterdir(), reverse=True):
            if d.is_dir() and d.name != "current":
                candidates.append(d)

    seen: set[Path] = set()
    best: tuple[int, Path] | None = None
    for cand in candidates:
        if not cand.is_dir():
            continue
        real = cand.resolve()
        if real in seen:
            continue
        seen.add(real)
        maj = _jdk_major_version(real)
        if maj is not None and maj >= min_major:
            # Prefer exact match or current JAVA_HOME if valid
            if env_java and real == Path(env_java).resolve():
                return real
            if maj == min_major:
                return real
            if best is None or maj < best[0]:
                best = (maj, real)

    if best is not None:
        return best[1]

    sys.exit(
        f"ERROR: No JDK >= {min_major} found (required by Ghidra).\n"
        f"Install via `brew install openjdk@{min_major}` or set JAVA_HOME."
    )


# ---------------------------------------------------------------------------
# Module resolution, hashing, and pure-Python ELF64 parser
# ---------------------------------------------------------------------------

def resolve_ko(spec: str) -> Path:
    p = Path(spec)
    if p.is_file():
        return p.resolve()
    rel = ROOT / spec
    if rel.is_file():
        return rel.resolve()
    cap = ROOT / "capture"
    if cap.is_dir():
        hits = sorted(cap.rglob(spec))
        hits = [
            h for h in hits
            if h.is_file()
            and ".disasm_cache" not in h.parts
            and ".decompile_cache" not in h.parts
        ]
        if hits:
            return hits[0].resolve()
    sys.exit(f"ERROR: module not found under repo or capture/: {spec}")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def module_cache_dir(ko: Path) -> tuple[Path, str]:
    st = ko.stat()
    key = str(ko)
    cache_map: dict[str, Any] = {}
    if STAT_CACHE_FILE.is_file():
        try:
            cache_map = json.loads(STAT_CACHE_FILE.read_text(encoding="utf-8"))
            entry = cache_map.get(key)
            if (
                isinstance(entry, dict)
                and entry.get("size") == st.st_size
                and entry.get("mtime_ns") == st.st_mtime_ns
                and isinstance(entry.get("sha256"), str)
            ):
                digest = entry["sha256"]
                return CACHE_ROOT / f"{ko.stem}-{digest[:12]}", digest
        except Exception:
            cache_map = {}

    digest = sha256_file(ko)
    cache_map[key] = {"size": st.st_size, "mtime_ns": st.st_mtime_ns, "sha256": digest}
    try:
        CACHE_ROOT.mkdir(parents=True, exist_ok=True)
        tmp = STAT_CACHE_FILE.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(cache_map), encoding="utf-8")
        tmp.replace(STAT_CACHE_FILE)
    except Exception:
        pass
    return CACHE_ROOT / f"{ko.stem}-{digest[:12]}", digest


def safe_func_filename(key: str) -> str:
    """Convert function key to a collision-free, filesystem-safe .c filename."""
    clean = re.sub(r"[^A-Za-z0-9._@-]+", "_", key)
    if len(clean) > 140 or clean != key:
        h = hashlib.sha1(key.encode("utf-8")).hexdigest()[:8]
        clean = f"{clean[:120]}_{h}"
    return f"{clean}.c"


def parse_elf64_ko(ko: Path) -> dict[str, Any]:
    """Fast pure-Python ELF64 parser for AArch64 .ko (ET_REL) symbols and call relocations.

    Returns:
      {
        "elf_funcs": [(sec_name, st_value, st_size, sym_name), ...],
        "call_relocs": [(sec_name, r_offset, "CALL26"|"JUMP26", target_sym), ...],
        "func_callees": {(sec_name, func_offset): [target_sym, ...]},
      }
    """
    data = ko.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return {"elf_funcs": [], "call_relocs": [], "func_callees": {}}

    (
        _e_type, _e_machine, _e_version, _e_entry, _e_phoff, e_shoff,
        _e_flags, _e_ehsize, _e_phentsize, _e_phnum, e_shentsize, e_shnum, e_shstrndx,
    ) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)

    if e_shoff == 0 or e_shnum == 0:
        return {"elf_funcs": [], "call_relocs": [], "func_callees": {}}

    sections = []
    for i in range(e_shnum):
        sh = struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize)
        sections.append({
            "idx": i,
            "sh_name": sh[0],
            "sh_type": sh[1],
            "sh_flags": sh[2],
            "sh_addr": sh[3],
            "sh_offset": sh[4],
            "sh_size": sh[5],
            "sh_link": sh[6],
            "sh_info": sh[7],
            "sh_addralign": sh[8],
            "sh_entsize": sh[9],
        })

    shstr_sec = sections[e_shstrndx]
    shstr = data[shstr_sec["sh_offset"]: shstr_sec["sh_offset"] + shstr_sec["sh_size"]]

    def cstr(buf: bytes, off: int) -> str:
        if off >= len(buf):
            return ""
        end = buf.find(b"\x00", off)
        return buf[off:end].decode("utf-8", "replace") if end != -1 else buf[off:].decode("utf-8", "replace")

    for s in sections:
        s["name"] = cstr(shstr, s["sh_name"])

    symtab = next((s for s in sections if s["sh_type"] == SHT_SYMTAB), None)
    if symtab is None or symtab["sh_entsize"] < 24:
        return {"elf_funcs": [], "call_relocs": [], "func_callees": {}}

    strtab_sec = sections[symtab["sh_link"]]
    strtab = data[strtab_sec["sh_offset"]: strtab_sec["sh_offset"] + strtab_sec["sh_size"]]

    num_syms = symtab["sh_size"] // symtab["sh_entsize"]
    sym_names: list[str] = [""] * num_syms
    sym_shndx: list[int] = [0] * num_syms
    sym_vals: list[int] = [0] * num_syms

    elf_funcs: list[tuple[str, int, int, str]] = []
    # Map sec_name -> sorted list of (start, end, name) for attributing relocs to functions
    sec_func_spans: dict[str, list[tuple[int, int, str]]] = {}

    base = symtab["sh_offset"]
    step = symtab["sh_entsize"]
    for i in range(num_syms):
        st_name, st_info, _st_other, st_shndx, st_value, st_size = struct.unpack_from(
            "<IBBHQQ", data, base + i * step
        )
        nm = cstr(strtab, st_name)
        sym_names[i] = nm
        sym_shndx[i] = st_shndx
        sym_vals[i] = st_value
        st_type = st_info & 0xF
        if st_type == STT_FUNC and nm and st_shndx != SHN_UNDEF and st_shndx < len(sections):
            sec_name = sections[st_shndx]["name"]
            elf_funcs.append((sec_name, st_value, st_size, nm))
            if st_size > 0:
                sec_func_spans.setdefault(sec_name, []).append((st_value, st_value + st_size, nm))

    for spans in sec_func_spans.values():
        spans.sort(key=lambda x: x[0])

    import bisect
    sec_starts = {sec: [x[0] for x in spans] for sec, spans in sec_func_spans.items()}

    call_relocs: list[tuple[str, int, str, str]] = []
    func_callees: dict[tuple[str, int], set[str]] = {}

    for s in sections:
        if s["sh_type"] != SHT_RELA or s["sh_entsize"] < 24:
            continue
        target_sec_idx = s["sh_info"]
        if target_sec_idx >= len(sections):
            continue
        target_sec = sections[target_sec_idx]
        if not (target_sec["sh_flags"] & 0x4):  # SHF_EXECINSTR
            continue
        sec_name = target_sec["name"]
        spans = sec_func_spans.get(sec_name)
        starts = sec_starts.get(sec_name)

        nrel = s["sh_size"] // s["sh_entsize"]
        rbase = s["sh_offset"]
        rstep = s["sh_entsize"]
        for i in range(nrel):
            r_offset, r_info, _r_addend = struct.unpack_from("<QQq", data, rbase + i * rstep)
            r_type = r_info & 0xFFFFFFFF
            if r_type not in (R_AARCH64_CALL26, R_AARCH64_JUMP26):
                continue
            r_sym = r_info >> 32
            if r_sym >= num_syms:
                continue
            target_name = sym_names[r_sym]
            if not target_name or target_name.startswith("."):
                continue
            kind = "CALL26" if r_type == R_AARCH64_CALL26 else "JUMP26"
            call_relocs.append((sec_name, r_offset, kind, target_name))
            if spans and starts:
                idx = bisect.bisect_right(starts, r_offset) - 1
                if idx >= 0:
                    fstart, fend, _fname = spans[idx]
                    if fstart <= r_offset < fend:
                        func_callees.setdefault((sec_name, fstart), set()).add(target_name)

    return {
        "elf_funcs": elf_funcs,
        "call_relocs": call_relocs,
        "func_callees": {k: sorted(v) for k, v in func_callees.items()},
    }


# ---------------------------------------------------------------------------
# Ghidra Headless runner
# ---------------------------------------------------------------------------

def sync_ghidra_scripts() -> Path:
    SCRIPTS_DIR.mkdir(parents=True, exist_ok=True)
    scripts = {
        "KoPreAnalysis.java": KO_PRE_ANALYSIS_JAVA.lstrip("\n"),
        "KoPostIndex.java": KO_POST_INDEX_JAVA.lstrip("\n"),
        "KoDecompile.java": KO_DECOMPILE_JAVA.lstrip("\n"),
    }
    for fname, content in scripts.items():
        target = SCRIPTS_DIR / fname
        if not target.is_file() or target.read_text(encoding="utf-8") != content:
            tmp = target.with_suffix(".java.tmp")
            tmp.write_text(content, encoding="utf-8")
            tmp.replace(target)
    return SCRIPTS_DIR


def run_headless(
    project_dir: Path,
    project_name: str,
    extra_args: list[str],
    log_path: Path,
    ghidra_home: Path,
    java_home: Path,
) -> subprocess.CompletedProcess[str]:
    """Run analyzeHeadless via an ephemeral dot-free symlink into `project_dir`.

    Ghidra 12+ rejects project paths containing any `.`-prefixed path segment
    (like `.decompile_cache`), so we bind a temporary symlink pointing at
    `project_dir` and remove the symlink immediately on exit. All Ghidra project
    files remain strictly inside `capture/.decompile_cache/`.
    """
    project_dir.mkdir(parents=True, exist_ok=True)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    scripts_dir = sync_ghidra_scripts()
    analyze_headless = ghidra_home / "support" / "analyzeHeadless"

    env = os.environ.copy()
    env["JAVA_HOME"] = str(java_home)
    env["PATH"] = f"{java_home / 'bin'}:{env.get('PATH', '')}"
    env.setdefault("GHIDRA_HEADLESS_MAXMEM", "4G")

    # Project location must not contain '.'-prefixed segments in Ghidra 12+;
    # scriptPath is passed directly so Ghidra reuses its compiled OSGi script bundle.
    with tempfile.TemporaryDirectory(prefix="opd2515_ghidra_") as tmp:
        proj_link = Path(tmp) / "proj"
        proj_link.symlink_to(project_dir.resolve())

        cmd = [
            str(analyze_headless),
            str(proj_link),
            project_name,
            "-scriptPath",
            str(scripts_dir.resolve()),
            *extra_args,
        ]
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=env,
        )
        log_path.write_text(proc.stdout, encoding="utf-8")
        return proc


# ---------------------------------------------------------------------------
# Indexing & cache management
# ---------------------------------------------------------------------------

def load_index(cache_dir: Path) -> dict[str, Any] | None:
    idx_path = cache_dir / "index.json"
    if not idx_path.is_file():
        return None
    try:
        data = json.loads(idx_path.read_text(encoding="utf-8"))
        if data.get("schema_version") == INDEX_SCHEMA_VERSION:
            return data
    except Exception:
        return None
    return None


def ensure_indexed(ko: Path, force: bool = False, full_analysis: bool = False, quiet: bool = False) -> tuple[Path, dict[str, Any]]:
    cache_dir, digest = module_cache_dir(ko)
    if not force:
        existing = load_index(cache_dir)
        project_gpr = cache_dir / "project" / f"{ko.stem}.gpr"
        if existing is not None and project_gpr.is_file():
            return cache_dir, existing

    ghidra_home = find_ghidra_home()
    ghidra_ver, java_min = read_ghidra_props(ghidra_home)
    java_home = find_compatible_jdk(java_min)

    java_maj = _jdk_major_version(java_home) or java_min
    t0 = time.monotonic()
    if not quiet:
        print(
            f"[index] {ko.name} ({ko.stat().st_size / (1024 * 1024):.1f} MiB) "
            f"using Ghidra {ghidra_ver} + JDK {java_maj} ...",
            file=sys.stderr,
            flush=True,
        )

    cache_dir.mkdir(parents=True, exist_ok=True)
    project_dir = cache_dir / "project"
    funcs_dir = cache_dir / "funcs"
    logs_dir = cache_dir / "logs"
    funcs_dir.mkdir(exist_ok=True)
    logs_dir.mkdir(exist_ok=True)

    # 1. Extract ELF64 ground-truth function & call relocation tables in Python (<0.5s)
    elf_info = parse_elf64_ko(ko)
    with tempfile.TemporaryDirectory(prefix="opd2515_ko_meta_") as tmp:
        tmp_p = Path(tmp)
        elf_funcs_tsv = tmp_p / "elf_funcs.tsv"
        elf_relocs_tsv = tmp_p / "elf_call_relocs.tsv"
        raw_index_json = tmp_p / "ghidra_index.json"

        with elf_funcs_tsv.open("w", encoding="utf-8") as f:
            for sec_name, st_val, st_sz, sym_name in elf_info["elf_funcs"]:
                f.write(f"{sec_name}\t{st_val:x}\t{st_sz:x}\t{sym_name}\n")

        with elf_relocs_tsv.open("w", encoding="utf-8") as f:
            for sec_name, r_off, kind, target_name in elf_info["call_relocs"]:
                f.write(f"{sec_name}\t{r_off:x}\t{kind}\t{target_name}\n")

        mode = "full" if full_analysis else "fast"
        log_path = logs_dir / "index.log"
        proc = run_headless(
            project_dir=project_dir,
            project_name=ko.stem,
            extra_args=[
                "-import", str(ko),
                "-overwrite",
                "-preScript", "KoPreAnalysis.java", mode,
                "-postScript", "KoPostIndex.java",
                str(raw_index_json),
                str(elf_funcs_tsv),
                str(elf_relocs_tsv),
            ],
            log_path=log_path,
            ghidra_home=ghidra_home,
            java_home=java_home,
        )

        if proc.returncode != 0 or not raw_index_json.is_file():
            tail = "\n".join(proc.stdout.splitlines()[-40:])
            sys.exit(
                f"ERROR: Ghidra headless indexing failed (rc={proc.returncode}).\n"
                f"Full log: {log_path}\n--- tail ---\n{tail}"
            )

        ghidra_data = json.loads(raw_index_json.read_text(encoding="utf-8"))

    # Attach ELF ground-truth callees and cache filenames to each function entry
    func_callees = elf_info["func_callees"]
    functions = ghidra_data["functions"]
    for key, meta in functions.items():
        meta["file"] = safe_func_filename(key)
        if not meta.get("is_external"):
            try:
                off_int = int(meta["elf_offset"], 16)
            except ValueError:
                off_int = -1
            ec = func_callees.get((meta["section"], off_int))
            if ec:
                meta["elf_callees"] = ec

    elapsed_s = round(time.monotonic() - t0, 2)
    index_doc = {
        "schema_version": INDEX_SCHEMA_VERSION,
        "module": ko.name,
        "module_path": str(ko),
        "sha256": digest,
        "size": ko.stat().st_size,
        "indexed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "index_elapsed_s": elapsed_s,
        "analysis_mode": "full" if full_analysis else "fast",
        "ghidra_version": ghidra_ver,
        "counts": ghidra_data["counts"],
        "relocations": ghidra_data["relocations"],
        "sections": ghidra_data["sections"],
        "aliases": ghidra_data["aliases"],
        "functions": functions,
    }

    idx_path = cache_dir / "index.json"
    tmp_idx = idx_path.with_suffix(".json.tmp")
    tmp_idx.write_text(json.dumps(index_doc), encoding="utf-8")
    tmp_idx.replace(idx_path)

    # Tiny sidecar for O(1) alias warnings without loading full index.json on cache hits
    alias_path = cache_dir / "aliases.json"
    tmp_alias = alias_path.with_suffix(".json.tmp")
    tmp_alias.write_text(json.dumps(ghidra_data["aliases"]), encoding="utf-8")
    tmp_alias.replace(alias_path)

    # If force re-indexing, purge stale cached .c files so they regenerate cleanly
    if force and funcs_dir.is_dir():
        for old_c in funcs_dir.glob("*.c"):
            old_c.unlink(missing_ok=True)

    return cache_dir, index_doc


def resolve_func_keys(index: dict[str, Any], requested: list[str]) -> tuple[list[str], list[str]]:
    """Resolve user-provided names/keys into index keys; returns (resolved_keys, missing)."""
    funcs = index["functions"]
    aliases = index.get("aliases", {})
    resolved: list[str] = []
    missing: list[str] = []
    seen: set[str] = set()
    for name in requested:
        if name in funcs:
            if name not in seen:
                resolved.append(name)
                seen.add(name)
            if name in aliases and len(aliases[name]) > 1:
                others = [k for k in aliases[name] if k != name]
                print(
                    f"NOTE: '{name}' has {len(aliases[name])} static copies; showing primary '{name}'. "
                    f"Other copies: {', '.join(others[:5])}",
                    file=sys.stderr,
                )
        else:
            missing.append(name)
    return resolved, missing


def decompile_keys(
    ko: Path,
    cache_dir: Path,
    index: dict[str, Any],
    keys: list[str],
    force: bool = False,
    timeout_sec: int = 45,
) -> dict[str, Any]:
    """Decompile any uncached keys in ONE headless invocation using `-process -noanalysis -readOnly`."""
    funcs = index["functions"]
    funcs_dir = cache_dir / "funcs"
    funcs_dir.mkdir(exist_ok=True)

    to_run: list[str] = []
    already_cached = 0
    for k in keys:
        meta = funcs[k]
        out_file = funcs_dir / meta["file"]
        if not force and out_file.is_file() and out_file.stat().st_size > 0:
            already_cached += 1
        else:
            to_run.append(k)

    if not to_run:
        return {
            "cached_hits": already_cached,
            "decompiled": 0,
            "failed": 0,
            "failures": [],
            "elapsed_s": 0.0,
        }

    ghidra_home = find_ghidra_home()
    _, java_min = read_ghidra_props(ghidra_home)
    java_home = find_compatible_jdk(java_min)

    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="opd2515_decomp_") as tmp:
        tmp_p = Path(tmp)
        manifest = tmp_p / "manifest.tsv"
        summary = tmp_p / "summary.json"
        with manifest.open("w", encoding="utf-8") as mf:
            for k in to_run:
                m = funcs[k]
                elf_callees = ",".join(m.get("elf_callees", []))
                mf.write(
                    f"{k}\t{m['address']}\t{m['section']}\t{m['elf_offset']}\t"
                    f"{m['file']}\t{elf_callees}\n"
                )

        log_path = cache_dir / "logs" / "decompile.log"
        proc = run_headless(
            project_dir=cache_dir / "project",
            project_name=ko.stem,
            extra_args=[
                "-process", ko.name,
                "-noanalysis",
                "-readOnly",
                "-postScript", "KoDecompile.java",
                str(manifest),
                str(summary),
                str(funcs_dir),
                ko.name,
                str(timeout_sec),
            ],
            log_path=log_path,
            ghidra_home=ghidra_home,
            java_home=java_home,
        )

        if proc.returncode != 0 or not summary.is_file():
            tail = "\n".join(proc.stdout.splitlines()[-35:])
            sys.exit(
                f"ERROR: Ghidra headless decompilation failed (rc={proc.returncode}).\n"
                f"Full log: {log_path}\n--- tail ---\n{tail}"
            )

        res = json.loads(summary.read_text(encoding="utf-8"))

    res["cached_hits"] = already_cached
    res["elapsed_s"] = round(time.monotonic() - t0, 2)
    return res


# ---------------------------------------------------------------------------
# Subcommand handlers
# ---------------------------------------------------------------------------

def cmd_index(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, idx = ensure_indexed(ko, force=args.force, full_analysis=args.full_analysis)
    counts = idx["counts"]
    rel = idx["relocations"]
    rel_path = cache_dir.relative_to(ROOT)
    print(
        f"OK: {ko.name} | functions={counts['internal']} (+{counts['external']} external) | "
        f"relocs={rel['total']} (failed={rel['failed']}, fixups={rel['fixups_applied']}) | "
        f"elapsed={idx['index_elapsed_s']}s | cache={rel_path}"
    )
    if rel["failed"] > 0:
        print("  WARN failed relocations sample:", file=sys.stderr)
        for s in rel.get("sample_failures", []):
            print(f"    {s}", file=sys.stderr)


def _format_cached_c(text: str, no_header: bool, max_lines: int) -> str:
    if no_header and text.startswith("/*\n"):
        end_hdr = text.find("*/\n")
        if end_hdr != -1:
            text = text[end_hdr + 3:]
    if max_lines and max_lines > 0:
        lines = text.splitlines()
        if len(lines) > max_lines:
            text = "\n".join(lines[:max_lines]) + f"\n... ({len(lines) - max_lines} more lines)\n"
    if not text.endswith("\n"):
        text += "\n"
    return text


def cmd_show(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, _ = module_cache_dir(ko)
    funcs_dir = cache_dir / "funcs"

    # Ultra-fast cache-hit path (<30ms even for 20 MiB .ko): skip loading full index.json
    if not args.force and (cache_dir / "index.json").is_file():
        direct_files = [funcs_dir / safe_func_filename(fn) for fn in args.functions]
        if all(p.is_file() and p.stat().st_size > 0 for p in direct_files):
            alias_path = cache_dir / "aliases.json"
            aliases: dict[str, list[str]] = {}
            if alias_path.is_file():
                try:
                    aliases = json.loads(alias_path.read_text(encoding="utf-8"))
                except Exception:
                    aliases = {}
            for i, (fn, path) in enumerate(zip(args.functions, direct_files)):
                if fn in aliases and len(aliases[fn]) > 1:
                    others = [k for k in aliases[fn] if k != fn]
                    print(
                        f"NOTE: '{fn}' has {len(aliases[fn])} static copies; showing primary '{fn}'. "
                        f"Other copies: {', '.join(others[:5])}",
                        file=sys.stderr,
                    )
                if i > 0:
                    sys.stdout.write("\n")
                sys.stdout.write(_format_cached_c(path.read_text(encoding="utf-8", errors="replace"), args.no_header, args.max_lines))
            return

    cache_dir, idx = ensure_indexed(ko, quiet=True)
    keys, missing = resolve_func_keys(idx, args.functions)
    for m in missing:
        print(f"MISSING: {m}", file=sys.stderr)

    if keys:
        res = decompile_keys(
            ko, cache_dir, idx, keys, force=args.force, timeout_sec=args.timeout
        )
        for fail in res.get("failures", []):
            print(f"DECOMPILE_ERROR: {fail}", file=sys.stderr)

        funcs_dir = cache_dir / "funcs"
        for i, k in enumerate(keys):
            out_file = funcs_dir / idx["functions"][k]["file"]
            if not out_file.is_file():
                continue
            text = out_file.read_text(encoding="utf-8", errors="replace")
            if i > 0:
                sys.stdout.write("\n")
            sys.stdout.write(_format_cached_c(text, args.no_header, args.max_lines))

    if missing and not keys:
        sys.exit(1)


def cmd_batch(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, idx = ensure_indexed(ko)
    funcs = idx["functions"]

    requested: list[str] = list(args.functions or [])
    if args.file:
        fpath = Path(args.file)
        if not fpath.is_file():
            sys.exit(f"ERROR: function list file not found: {fpath}")
        for line in fpath.read_text(encoding="utf-8").splitlines():
            line = line.split("#", 1)[0].strip()
            if line:
                requested.append(line)

    if args.all_prefix:
        prefixes = tuple(args.all_prefix)
        for k, meta in funcs.items():
            if meta.get("is_external"):
                continue
            if meta["name"].startswith(prefixes):
                requested.append(k)

    if args.regex:
        rx = re.compile(args.regex, re.IGNORECASE)
        for k, meta in funcs.items():
            if meta.get("is_external"):
                continue
            if rx.search(meta["name"]):
                requested.append(k)

    if not requested:
        sys.exit("ERROR: specify function names, --file, --all-prefix, or --regex")

    keys, missing = resolve_func_keys(idx, requested)
    if args.limit and args.limit > 0 and len(keys) > args.limit:
        print(
            f"NOTE: matched {len(keys)} functions, capped to --limit {args.limit}",
            file=sys.stderr,
        )
        keys = keys[: args.limit]

    for m in missing[:20]:
        print(f"MISSING: {m}", file=sys.stderr)
    if len(missing) > 20:
        print(f"MISSING: ... (+{len(missing) - 20} more)", file=sys.stderr)

    res = decompile_keys(
        ko, cache_dir, idx, keys, force=args.force, timeout_sec=args.timeout
    )
    rel_path = (cache_dir / "funcs").relative_to(ROOT)
    print(
        f"OK: {ko.name} | requested={len(keys)} | cached_hits={res['cached_hits']} | "
        f"decompiled={res['decompiled']} | failed={res['failed']} | "
        f"elapsed={res['elapsed_s']}s | dir={rel_path}"
    )
    for fail in res.get("failures", [])[:20]:
        print(f"  FAIL: {fail}", file=sys.stderr)


def cmd_find(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, idx = ensure_indexed(ko, quiet=True)
    rx = re.compile(args.pattern, re.IGNORECASE)
    funcs_dir = cache_dir / "funcs"

    matches = []
    for k, meta in idx["functions"].items():
        if not args.include_external and meta.get("is_external"):
            continue
        if not rx.search(k):
            continue
        is_cached = (funcs_dir / meta["file"]).is_file()
        if args.cached_only and not is_cached:
            continue
        matches.append((k, meta, is_cached))

    for k, meta, is_cached in matches[: args.limit]:
        tag = "[cached]" if is_cached else "        "
        print(f"{tag} {meta['section']}+{meta['elf_offset']:<10} size={meta['size']:<6} {k}")

    if len(matches) > args.limit:
        print(f"... ({len(matches) - args.limit} more matches; pass --limit N)")


def cmd_grep(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, idx = ensure_indexed(ko, quiet=True)
    funcs_dir = cache_dir / "funcs"
    c_files = sorted(funcs_dir.glob("*.c")) if funcs_dir.is_dir() else []
    if not c_files:
        print(
            f"NOTE: 0 decompiled functions cached for {ko.name} yet.\n"
            f"Run `python3 scripts/ko_decompile_cache.py batch {ko.name} --all-prefix <prefix>` "
            f"or `show {ko.name} <func>` first.",
            file=sys.stderr,
        )
        return

    file_to_key = {meta["file"]: k for k, meta in idx["functions"].items()}
    rx = re.compile(args.pattern, re.IGNORECASE if args.ignore_case else 0)
    func_rx = re.compile(args.func, re.IGNORECASE) if args.func else None

    shown = 0
    for cf in c_files:
        fkey = file_to_key.get(cf.name, cf.stem)
        if func_rx and not func_rx.search(fkey):
            continue
        with cf.open("r", encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if rx.search(line):
                    print(f"[{fkey}:{lineno}] {line.rstrip()}")
                    shown += 1
                    if shown >= args.limit:
                        print(f"... (hit --limit {args.limit})")
                        return

    if shown == 0:
        print(f"(0 matches across {len(c_files)} cached functions)", file=sys.stderr)


def cmd_status(args: argparse.Namespace) -> None:
    ko = resolve_ko(args.module)
    cache_dir, digest = module_cache_dir(ko)
    idx = load_index(cache_dir)
    if idx is None:
        print(f"NOT INDEXED: {ko.name} (expected cache @ {cache_dir.relative_to(ROOT)})")
        return
    funcs_dir = cache_dir / "funcs"
    cached_files = list(funcs_dir.glob("*.c")) if funcs_dir.is_dir() else []
    total_bytes = sum(p.stat().st_size for p in cache_dir.rglob("*") if p.is_file())
    counts = idx["counts"]
    rel = idx["relocations"]
    print(f"Module:       {ko.name} (sha256={digest[:12]}...)")
    print(f"Cache dir:    {cache_dir.relative_to(ROOT)} ({total_bytes / (1024 * 1024):.1f} MiB)")
    print(f"Ghidra:       {idx.get('ghidra_version')} (mode={idx.get('analysis_mode')}, indexed in {idx.get('index_elapsed_s')}s)")
    print(f"Functions:    {counts['internal']} internal, {counts['external']} external")
    print(f"Cached .c:    {len(cached_files)} decompiled")
    print(f"Relocations:  {rel['total']} total, {rel['failed']} failed, {rel['fixups_applied']} fixups")


def main() -> None:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_idx = sub.add_parser("index", help="Import & analyze .ko into persistent Ghidra cache")
    p_idx.add_argument("module", help="Module filename (auto-searched in capture/) or path")
    p_idx.add_argument("--force", action="store_true", help="Re-import & re-analyze from scratch")
    p_idx.add_argument("--full-analysis", action="store_true", help="Enable slow variadic signature analyzer")
    p_idx.set_defaults(fn=cmd_index)

    p_show = sub.add_parser("show", help="Show cached C pseudo-code (<100ms) or decompile on demand")
    p_show.add_argument("module")
    p_show.add_argument("functions", nargs="+")
    p_show.add_argument("--force", action="store_true", help="Re-decompile even if cached")
    p_show.add_argument("--max-lines", type=int, default=0)
    p_show.add_argument("--no-header", action="store_true", help="Omit metadata header comment")
    p_show.add_argument("--timeout", type=int, default=45, help="Per-function decompiler timeout (s)")
    p_show.set_defaults(fn=cmd_show)

    p_batch = sub.add_parser("batch", help="Batch decompile functions in a single JVM launch")
    p_batch.add_argument("module")
    p_batch.add_argument("functions", nargs="*")
    p_batch.add_argument("--file", help="Text file with one function name per line")
    p_batch.add_argument("--all-prefix", action="append", help="Decompile all functions starting with PREFIX (repeatable)")
    p_batch.add_argument("--regex", help="Decompile all functions matching REGEX")
    p_batch.add_argument("--limit", type=int, default=0, help="Cap number of functions to decompile")
    p_batch.add_argument("--force", action="store_true", help="Re-decompile even if already cached")
    p_batch.add_argument("--timeout", type=int, default=45, help="Per-function decompiler timeout (s)")
    p_batch.set_defaults(fn=cmd_batch)

    p_find = sub.add_parser("find", help="Regex search function names in index.json")
    p_find.add_argument("module")
    p_find.add_argument("pattern")
    p_find.add_argument("--limit", type=int, default=50)
    p_find.add_argument("--include-external", action="store_true")
    p_find.add_argument("--cached-only", action="store_true")
    p_find.set_defaults(fn=cmd_find)

    p_grep = sub.add_parser("grep", help="Regex search across cached C pseudo-code")
    p_grep.add_argument("module")
    p_grep.add_argument("pattern")
    p_grep.add_argument("-i", "--ignore-case", action="store_true")
    p_grep.add_argument("--func", help="Only search functions whose name matches regex")
    p_grep.add_argument("--limit", type=int, default=40)
    p_grep.set_defaults(fn=cmd_grep)

    p_st = sub.add_parser("status", help="Show cache status and stats for a module")
    p_st.add_argument("module")
    p_st.set_defaults(fn=cmd_status)

    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
