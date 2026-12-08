// Ghidra Headless Java post-script for DW8XLCE (Launch.exe)
// Compatible with Ghidra 11.x / 12.x (JDK 21/25, no Jython dependency)
//
// Exports targeted reverse-engineering reports for:
//   1. All 9 VCOMP100.DLL OpenMP IAT entries & thunks, every call site,
//      raw arg-push disassembly, microtask discovery & decompilation.
//   2. Registry configuration (RegOpenKeyExA/RegQueryValueExA/RegCreateKeyExA/
//      RegSetValueExA, key builder 0x009c3190, wrappers & callers up to 3 hops)
//      and save-data path builders (SHGetSpecialFolderPathA, SHCreateDirectoryExA).
//   3. Dynamic loading audit (LoadLibraryA 0x005abb80, GetProcAddress 0x005ae710 /
//      0x005ae7f0, and their callers).
//
// Usage:
//   analyzeHeadless /tmp/dw8_ghidra_proj dw8 -process Launch.exe -noanalysis \
//       -scriptPath <repo>/tools -postScript GhidraExportVcompConfig.java <outDir>
//@category DW8Recomp

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressFactory;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.symbol.*;

import java.io.*;
import java.util.*;

public class GhidraExportVcompConfig extends GhidraScript {

    private FunctionManager fm;
    private ReferenceManager rm;
    private SymbolTable st;
    private Listing listing;
    private Memory mem;
    private AddressFactory af;
    private DecompInterface decomp;

    private Address addr(long va) {
        return af.getDefaultAddressSpace().getAddress(va);
    }

    private String fmtFunc(Function f) {
        if (f == null) return "<no_func>";
        return String.format("%s @ 0x%08x (size=%d)",
            f.getName(), f.getEntryPoint().getOffset(), f.getBody().getNumAddresses());
    }

    private String decompile(Function f, int maxChars) {
        if (f == null) return "/* null function */\n";
        DecompileResults res = decomp.decompileFunction(f, 45, monitor);
        if (res != null && res.decompileCompleted() && res.getDecompiledFunction() != null) {
            String c = res.getDecompiledFunction().getC();
            if (maxChars > 0 && c.length() > maxChars) {
                return c.substring(0, maxChars) + "\n/* ... truncated ... */\n";
            }
            return c;
        }
        return "/* decompile failed */\n";
    }

    private void dumpPrecedingInstructions(PrintWriter pw, Address callSite, int count) {
        List<Instruction> list = new ArrayList<>();
        Instruction cur = listing.getInstructionAt(callSite);
        if (cur == null) cur = listing.getInstructionContaining(callSite);
        if (cur == null) return;
        list.add(cur);
        Instruction prev = cur.getPrevious();
        for (int i = 0; i < count && prev != null; i++) {
            list.add(prev);
            prev = prev.getPrevious();
        }
        Collections.reverse(list);
        for (Instruction inst : list) {
            String mark = inst.getAddress().equals(cur.getAddress()) ? ">>> " : "    ";
            StringBuilder refNote = new StringBuilder();
            for (Reference r : inst.getReferencesFrom()) {
                if (!r.getReferenceType().isFallthrough()) {
                    Address to = r.getToAddress();
                    Symbol s = st.getPrimarySymbol(to);
                    String sname = (s != null) ? s.getName() : "";
                    refNote.append(String.format(" ; -> %s (%s %s)", to, r.getReferenceType(), sname));
                }
            }
            pw.printf("%s0x%08x: %-36s%s%n", mark, inst.getAddress().getOffset(), inst.toString(), refNote);
        }
        // Also print next 2 instructions (e.g. add esp, N for cdecl cleanup)
        Instruction nxt = cur.getNext();
        for (int i = 0; i < 2 && nxt != null; i++) {
            pw.printf("    0x%08x: %s%n", nxt.getAddress().getOffset(), nxt.toString());
            nxt = nxt.getNext();
        }
    }

    private Set<Function> collectCallers(Function target) {
        Set<Function> out = new LinkedHashSet<>();
        if (target == null) return out;
        for (Reference ref : rm.getReferencesTo(target.getEntryPoint())) {
            Function caller = fm.getFunctionContaining(ref.getFromAddress());
            if (caller != null && !caller.equals(target)) {
                out.add(caller);
            }
        }
        return out;
    }

    private List<Address> collectAllRefsToIatAndThunks(long iatVa) {
        Set<Address> targets = new LinkedHashSet<>();
        Address iatAddr = addr(iatVa);
        targets.add(iatAddr);
        for (Reference r : rm.getReferencesTo(iatAddr)) {
            Address from = r.getFromAddress();
            Instruction inst = listing.getInstructionAt(from);
            Function f = fm.getFunctionContaining(from);
            // Detect jmp dword ptr [iat] thunk whether or not Ghidra marked isThunk()
            if (f != null && (f.isThunk() || f.getBody().getNumAddresses() <= 8)) {
                targets.add(f.getEntryPoint());
            } else if (inst != null && inst.getMnemonicString().equalsIgnoreCase("JMP")) {
                targets.add(from);
            }
        }
        List<Address> callSites = new ArrayList<>();
        Set<Address> seen = new HashSet<>();
        for (Address t : targets) {
            for (Reference r : rm.getReferencesTo(t)) {
                Address from = r.getFromAddress();
                if (targets.contains(from)) continue;
                // Skip the JMP thunk itself if it references iatAddr
                Function cf = fm.getFunctionContaining(from);
                if (cf != null && targets.contains(cf.getEntryPoint()) && !t.equals(cf.getEntryPoint())) {
                    continue;
                }
                if (r.getReferenceType().isData() && !r.getReferenceType().isCall() && !r.getReferenceType().isJump()) {
                    // Keep code-section references (e.g., mov reg, [iat]) but skip non-.text data
                    if (listing.getInstructionContaining(from) == null) continue;
                }
                if (seen.add(from)) {
                    callSites.add(from);
                }
            }
        }
        callSites.sort(Comparator.naturalOrder());
        return callSites;
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String outDir = (args.length >= 1 && !args[0].isEmpty()) ? args[0] : "/tmp/dw8_vcomp_config";
        new File(outDir).mkdirs();

        fm = currentProgram.getFunctionManager();
        rm = currentProgram.getReferenceManager();
        st = currentProgram.getSymbolTable();
        listing = currentProgram.getListing();
        mem = currentProgram.getMemory();
        af = currentProgram.getAddressFactory();

        decomp = new DecompInterface();
        decomp.openProgram(currentProgram);

        exportVcomp(new File(outDir, "vcomp_report.txt"));
        exportRegistryAndSave(new File(outDir, "registry_save_report.txt"));
        exportDynamicLoad(new File(outDir, "dynload_report.txt"));

        decomp.dispose();
        println("[DW8Recomp] GhidraExportVcompConfig completed -> " + outDir);
    }

    private void exportVcomp(File outFile) throws Exception {
        long[][] vcompEntries = new long[][] {
            { 0x009d32a4L, 0L }, // omp_set_num_threads
            { 0x009d32a8L, 0L }, // omp_get_num_procs
            { 0x009d32acL, 0x009cd570L }, // _vcomp_barrier
            { 0x009d32b0L, 0x009cd576L }, // _vcomp_for_dynamic_next
            { 0x009d32b4L, 0x009cd57cL }, // _vcomp_for_dynamic_init
            { 0x009d32b8L, 0x009cd582L }, // _vcomp_fork
            { 0x009d32bcL, 0x009cd588L }, // _vcomp_for_static_end
            { 0x009d32c0L, 0x009cd58eL }, // _vcomp_for_static_init
            { 0x009d32c4L, 0x009cd594L }, // _vcomp_set_num_threads
        };
        String[] vcompNames = new String[] {
            "omp_set_num_threads",
            "omp_get_num_procs",
            "_vcomp_barrier",
            "_vcomp_for_dynamic_next",
            "_vcomp_for_dynamic_init",
            "_vcomp_fork",
            "_vcomp_for_static_end",
            "_vcomp_for_static_init",
            "_vcomp_set_num_threads"
        };

        Set<Function> forkCallers = new LinkedHashSet<>();
        Set<Function> otherVcompCallers = new LinkedHashSet<>();
        Set<Function> microtasks = new LinkedHashSet<>();

        try (PrintWriter pw = new PrintWriter(new FileWriter(outFile))) {
            pw.println("========================================================================");
            pw.println("VCOMP100.DLL OpenMP Complete Call-Site & Microtask Report");
            pw.println("========================================================================");

            for (int i = 0; i < vcompNames.length; i++) {
                String name = vcompNames[i];
                long iatVa = vcompEntries[i][0];
                long thunkVa = vcompEntries[i][1];

                Symbol iatSym = st.getPrimarySymbol(addr(iatVa));
                Symbol thunkSym = (thunkVa != 0) ? st.getPrimarySymbol(addr(thunkVa)) : null;

                List<Address> sites = new ArrayList<>();
                Set<Address> seen = new LinkedHashSet<>();
                seen.addAll(collectAllRefsToIatAndThunks(iatVa));
                if (thunkVa != 0) {
                    for (Reference r : rm.getReferencesTo(addr(thunkVa))) {
                        seen.add(r.getFromAddress());
                    }
                }
                sites.addAll(seen);
                sites.sort(Comparator.naturalOrder());

                pw.printf("%n--- %s | IAT=0x%08x (%s) | Thunk=%s (%s) | CallSites=%d ---%n",
                    name, iatVa, iatSym != null ? iatSym.getName() : "none",
                    thunkVa != 0 ? String.format("0x%08x", thunkVa) : "direct",
                    thunkSym != null ? thunkSym.getName() : "none",
                    sites.size());

                for (Address site : sites) {
                    Function caller = fm.getFunctionContaining(site);
                    pw.printf("  CallSite=0x%08x  Caller=%s%n", site.getOffset(), fmtFunc(caller));
                    if (caller != null) {
                        if ("_vcomp_fork".equals(name)) {
                            forkCallers.add(caller);
                            // Dump preceding instructions to capture exact pushed args
                            dumpPrecedingInstructions(pw, site, 14);
                            // Try to identify pushed microtask function pointer in preceding 10 insns
                            Instruction cur = listing.getInstructionAt(site);
                            Instruction p = (cur != null) ? cur.getPrevious() : null;
                            for (int k = 0; k < 12 && p != null; k++, p = p.getPrevious()) {
                                for (Reference r : p.getReferencesFrom()) {
                                    Address to = r.getToAddress();
                                    Function maybeMt = fm.getFunctionAt(to);
                                    if (maybeMt != null && !maybeMt.isExternal() && to.getOffset() < 0x009cd500L) {
                                        microtasks.add(maybeMt);
                                        pw.printf("    [DETECTED MICROTASK CANDIDATE]: %s%n", fmtFunc(maybeMt));
                                    }
                                }
                            }
                        } else {
                            otherVcompCallers.add(caller);
                            if (name.startsWith("omp_") || name.equals("_vcomp_set_num_threads") ||
                                name.equals("_vcomp_for_static_init") || name.equals("_vcomp_for_dynamic_init")) {
                                dumpPrecedingInstructions(pw, site, 8);
                            }
                        }
                    }
                }
            }

            // Decompile all _vcomp_fork callers and show their callers (2 levels up)
            pw.println("\n========================================================================");
            pw.printf("DECOMPILED _vcomp_fork CALLERS (%d unique functions)%n", forkCallers.size());
            pw.println("========================================================================");
            for (Function f : forkCallers) {
                pw.printf("%n### FORK CALLER: %s%n", fmtFunc(f));
                Set<Function> up1 = collectCallers(f);
                pw.printf("  Called by (%d): ", up1.size());
                for (Function u : up1) pw.printf("%s; ", fmtFunc(u));
                pw.println();
                // Check data/vtable references to f
                for (Reference r : rm.getReferencesTo(f.getEntryPoint())) {
                    if (r.getReferenceType().isData()) {
                        pw.printf("  DATA/VTABLE REF from 0x%08x%n", r.getFromAddress().getOffset());
                    }
                }
                pw.println(decompile(f, 8000));
            }

            // Decompile all detected microtasks AND any function calling _vcomp_for_* / _vcomp_barrier
            Set<Function> allMicrotasks = new LinkedHashSet<>();
            allMicrotasks.addAll(microtasks);
            allMicrotasks.addAll(otherVcompCallers);

            pw.println("\n========================================================================");
            pw.printf("DECOMPILED MICROTASKS & VCOMP HELPERS (%d unique functions)%n", allMicrotasks.size());
            pw.println("========================================================================");
            for (Function f : allMicrotasks) {
                pw.printf("%n### MICROTASK / VCOMP FUNC: %s%n", fmtFunc(f));
                pw.printf("  Prototype: %s | CallingConv: %s | Purge: %d%n",
                    f.getPrototypeString(false, false), f.getCallingConventionName(), f.getStackPurgeSize());
                // Print first 8 and last 8 instructions for exact ABI / stack purge verification
                InstructionIterator ii = listing.getInstructions(f.getBody(), true);
                List<Instruction> insns = new ArrayList<>();
                while (ii.hasNext()) insns.add(ii.next());
                pw.println("  [Prologue]");
                for (int k = 0; k < Math.min(8, insns.size()); k++) {
                    pw.printf("    0x%08x: %s%n", insns.get(k).getAddress().getOffset(), insns.get(k));
                }
                pw.println("  [Epilogue]");
                for (int k = Math.max(0, insns.size() - 8); k < insns.size(); k++) {
                    pw.printf("    0x%08x: %s%n", insns.get(k).getAddress().getOffset(), insns.get(k));
                }
                pw.println(decompile(f, 10000));
            }
        }
    }

    private void exportRegistryAndSave(File outFile) throws Exception {
        long[] seedVas = new long[] {
            0x009c3df0L, // RegOpenKeyExA + RegQueryValueExA
            0x009c3e90L, // RegCreateKeyExA + RegSetValueExA
            0x009c3190L, // Registry key path builder
            0x009c3380L, // SHGetSpecialFolderPathA caller 1
            0x009c3670L, // SHGetSpecialFolderPathA caller 2
            0x009c2fe0L, // SHGetSpecialFolderPathA caller 3
        };
        long[] shCreateSites = new long[] {
            0x009c3896L,
            0x009c72d0L,
            0x009c80d0L,
        };

        try (PrintWriter pw = new PrintWriter(new FileWriter(outFile))) {
            pw.println("========================================================================");
            pw.println("Registry Configuration & Save-Data Path Reverse-Engineering Report");
            pw.println("========================================================================");

            Set<Function> toDecompile = new LinkedHashSet<>();
            Map<Function, Integer> depthMap = new LinkedHashMap<>();

            Queue<Function> queue = new ArrayDeque<>();
            for (long va : seedVas) {
                Function f = fm.getFunctionContaining(addr(va));
                if (f != null && !depthMap.containsKey(f)) {
                    depthMap.put(f, 0);
                    queue.add(f);
                    toDecompile.add(f);
                }
            }
            for (long site : shCreateSites) {
                Function f = fm.getFunctionContaining(addr(site));
                if (f != null && !depthMap.containsKey(f)) {
                    depthMap.put(f, 0);
                    queue.add(f);
                    toDecompile.add(f);
                }
            }

            // BFS up to 3 levels of callers for registry functions, 2 levels for save-path functions
            while (!queue.isEmpty()) {
                Function cur = queue.poll();
                int d = depthMap.get(cur);
                long va = cur.getEntryPoint().getOffset();
                int maxDepth = (va == 0x009c3df0L || va == 0x009c3e90L || va == 0x009c3190L || d >= 1) ? 3 : 2;
                if (d >= maxDepth) continue;
                Set<Function> callers = collectCallers(cur);
                if (callers.size() > 60) {
                    pw.printf("[NOTE] Skipping caller expansion for %s (%d callers)%n", fmtFunc(cur), callers.size());
                    continue;
                }
                for (Function c : callers) {
                    if (!depthMap.containsKey(c)) {
                        depthMap.put(c, d + 1);
                        queue.add(c);
                        toDecompile.add(c);
                    }
                }
            }

            pw.printf("%nTotal collected functions (seeds + callers): %d%n", toDecompile.size());
            for (Map.Entry<Function, Integer> e : depthMap.entrySet()) {
                Function f = e.getKey();
                Set<Function> callers = collectCallers(f);
                pw.printf("  [depth=%d] %s | callers=%d%n", e.getValue(), fmtFunc(f), callers.size());
            }

            for (Function f : toDecompile) {
                int d = depthMap.getOrDefault(f, -1);
                pw.printf("%n====================================================================%n");
                pw.printf("FUNC [depth=%d]: %s%n", d, fmtFunc(f));
                Set<Function> callers = collectCallers(f);
                pw.print("Callers: ");
                for (Function c : callers) pw.printf("%s; ", fmtFunc(c));
                pw.println();

                // Dump all string data references inside this function
                InstructionIterator ii = listing.getInstructions(f.getBody(), true);
                Set<String> strRefs = new LinkedHashSet<>();
                while (ii.hasNext()) {
                    Instruction inst = ii.next();
                    for (Reference r : inst.getReferencesFrom()) {
                        Address to = r.getToAddress();
                        Data dat = listing.getDataAt(to);
                        if (dat != null && dat.hasStringValue()) {
                            strRefs.add(String.format("0x%08x: %s", to.getOffset(), dat.getDefaultValueRepresentation()));
                        } else if (to.getOffset() >= 0x009d3000L && to.getOffset() < 0x00d50000L) {
                            // Try reading raw ASCII string if not defined as Data yet
                            String raw = tryReadCString(to);
                            if (raw != null && raw.length() >= 3) {
                                strRefs.add(String.format("0x%08x (raw): \"%s\"", to.getOffset(), raw));
                            }
                        }
                    }
                }
                if (!strRefs.isEmpty()) {
                    pw.println("Referenced strings:");
                    for (String s : strRefs) pw.println("  " + s);
                }

                // For depth 0 seed funcs, also dump full disassembly (they're small and have custom reg calling conv!)
                if (d == 0) {
                    pw.println("--- Disassembly ---");
                    InstructionIterator di = listing.getInstructions(f.getBody(), true);
                    int cnt = 0;
                    while (di.hasNext() && cnt < 180) {
                        Instruction inst = di.next();
                        pw.printf("  0x%08x: %s%n", inst.getAddress().getOffset(), inst);
                        cnt++;
                    }
                }

                pw.println("--- Decompiled ---");
                pw.println(decompile(f, 12000));
            }
        }
    }

    private void exportDynamicLoad(File outFile) throws Exception {
        long[] dynSeedVas = new long[] {
            0x005abb80L, // LoadLibraryA caller
            0x005ae710L, // GetProcAddress caller 1
            0x005ae7f0L, // GetProcAddress caller 2
            0x005c3af7L, // ___crtMessageBoxW
            0x005b921eL, // __mtinit
            0x005b1764L, // ___crtCorExitProcess
        };

        try (PrintWriter pw = new PrintWriter(new FileWriter(outFile))) {
            pw.println("========================================================================");
            pw.println("Dynamic Loading Audit (LoadLibraryA / GetProcAddress)");
            pw.println("========================================================================");

            Set<Function> funcs = new LinkedHashSet<>();
            for (long va : dynSeedVas) {
                Function f = fm.getFunctionContaining(addr(va));
                if (f != null) {
                    funcs.add(f);
                    if (va == 0x005abb80L || va == 0x005ae710L || va == 0x005ae7f0L) {
                        Set<Function> up1 = collectCallers(f);
                        funcs.addAll(up1);
                        for (Function u : up1) {
                            Set<Function> up2 = collectCallers(u);
                            if (up2.size() <= 15) funcs.addAll(up2);
                        }
                    }
                }
            }

            for (Function f : funcs) {
                pw.printf("%n====================================================================%n");
                pw.printf("FUNC: %s%n", fmtFunc(f));
                Set<Function> callers = collectCallers(f);
                pw.print("Callers: ");
                for (Function c : callers) pw.printf("%s; ", fmtFunc(c));
                pw.println();

                InstructionIterator ii = listing.getInstructions(f.getBody(), true);
                Set<String> strRefs = new LinkedHashSet<>();
                while (ii.hasNext()) {
                    Instruction inst = ii.next();
                    for (Reference r : inst.getReferencesFrom()) {
                        Address to = r.getToAddress();
                        Data dat = listing.getDataAt(to);
                        if (dat != null && dat.hasStringValue()) {
                            strRefs.add(String.format("0x%08x: %s", to.getOffset(), dat.getDefaultValueRepresentation()));
                        } else if (to.getOffset() >= 0x009d3000L && to.getOffset() < 0x00d50000L) {
                            String raw = tryReadCString(to);
                            if (raw != null && raw.length() >= 3) {
                                strRefs.add(String.format("0x%08x (raw): \"%s\"", to.getOffset(), raw));
                            }
                        }
                    }
                }
                if (!strRefs.isEmpty()) {
                    pw.println("Referenced strings:");
                    for (String s : strRefs) pw.println("  " + s);
                }

                pw.println("--- Disassembly (first 80 insns) ---");
                InstructionIterator di = listing.getInstructions(f.getBody(), true);
                int cnt = 0;
                while (di.hasNext() && cnt < 80) {
                    Instruction inst = di.next();
                    pw.printf("  0x%08x: %s%n", inst.getAddress().getOffset(), inst);
                    cnt++;
                }

                pw.println("--- Decompiled ---");
                pw.println(decompile(f, 8000));
            }
        }
    }

    private String tryReadCString(Address a) {
        try {
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < 128; i++) {
                byte b = mem.getByte(a.add(i));
                if (b == 0) break;
                if (b < 0x20 || b > 0x7e) return null;
                sb.append((char) b);
            }
            return sb.toString();
        } catch (Exception e) {
            return null;
        }
    }
}
