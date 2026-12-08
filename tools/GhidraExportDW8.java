// Ghidra Headless Java post-script for DW8XLCE (Launch.exe)
// Compatible with Ghidra 11.x and 12.x (no Jython dependency)
// Exports:
//   - Launch_funcs.txt (format for pcrecomp lift32_cpu.py: "0xADDR  size  name")
//   - dw8_xref_report.txt (bind refs, switch tables, critical API xrefs)
//   - dw8_key_decompiled.txt (decompiled C of VCOMP100, CoCreateInstance, D3D9, DInput8, RegOpenKeyExA callers)
//@category DW8Recomp

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressIterator;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.*;

import java.io.*;
import java.util.*;

public class GhidraExportDW8 extends GhidraScript {

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        String outDir = (args.length >= 1 && !args[0].isEmpty()) ? args[0] : "/tmp/dw8_analysis";
        new File(outDir).mkdirs();

        FunctionManager fm = currentProgram.getFunctionManager();
        ReferenceManager rm = currentProgram.getReferenceManager();
        SymbolTable st = currentProgram.getSymbolTable();
        Memory mem = currentProgram.getMemory();
        Listing listing = currentProgram.getListing();

        // 1. Export Launch_funcs.txt for pcrecomp lift32_cpu.py
        File funcsFile = new File(outDir, "Launch_funcs.txt");
        int totalFuncs = 0;
        int internalFuncs = 0;
        try (PrintWriter pw = new PrintWriter(new FileWriter(funcsFile))) {
            FunctionIterator fi = fm.getFunctions(true);
            while (fi.hasNext()) {
                Function f = fi.next();
                totalFuncs++;
                if (f.isExternal()) continue;
                internalFuncs++;
                long va = f.getEntryPoint().getOffset();
                long size = f.getBody().getNumAddresses();
                String name = f.getName().replaceAll("\\s+", "_");
                pw.printf("0x%08x  %d  %s%n", va, size, name);
            }
        }

        // 2. Check references into .bind section
        List<String> bindRefs = new ArrayList<>();
        MemoryBlock bindBlock = mem.getBlock(".bind");
        if (bindBlock != null) {
            Address start = bindBlock.getStart();
            Address end = bindBlock.getEnd();
            AddressIterator it = rm.getReferenceDestinationIterator(start, true);
            while (it.hasNext()) {
                Address dst = it.next();
                if (dst.compareTo(end) > 0) break;
                for (Reference ref : rm.getReferencesTo(dst)) {
                    Address src = ref.getFromAddress();
                    MemoryBlock sb = mem.getBlock(src);
                    if (sb != null && !".bind".equals(sb.getName())) {
                        bindRefs.add(String.format("%s (%s) -> %s [%s]",
                            src, sb.getName(), dst, ref.getReferenceType()));
                    }
                }
            }
        }

        // 3. Count resolved computed jumps (switch tables)
        int switchTables = 0;
        InstructionIterator ii = listing.getInstructions(true);
        while (ii.hasNext()) {
            Instruction inst = ii.next();
            if (inst.getFlowType().isComputed() && inst.getFlowType().isJump()) {
                int jTargets = 0;
                for (Reference r : inst.getReferencesFrom()) {
                    if (r.getReferenceType().isJump()) jTargets++;
                }
                if (jTargets >= 2) switchTables++;
            }
        }

        // 4. Collect xrefs to critical APIs
        String[] targetApis = new String[] {
            "_vcomp_fork", "_vcomp_barrier", "_vcomp_for_static_init", "_vcomp_for_dynamic_init",
            "omp_set_num_threads", "omp_get_num_procs",
            "Direct3DCreate9", "D3DXGetShaderConstantTable",
            "DirectInput8Create",
            "CoCreateInstance", "CoInitialize", "CoInitializeEx",
            "RegOpenKeyExA", "RegCreateKeyExA", "RegQueryValueExA", "RegSetValueExA",
            "SHGetSpecialFolderPathA",
            "LoadLibraryA", "LoadLibraryW", "GetProcAddress",
            "SteamAPI_Init"
        };

        Map<String, List<Function>> callersToDecompile = new LinkedHashMap<>();
        Set<String> decompApis = new HashSet<>(Arrays.asList(
            "_vcomp_fork", "CoCreateInstance", "Direct3DCreate9",
            "DirectInput8Create", "RegOpenKeyExA", "D3DXGetShaderConstantTable"
        ));

        File xrefFile = new File(outDir, "dw8_xref_report.txt");
        try (PrintWriter pw = new PrintWriter(new FileWriter(xrefFile))) {
            pw.println("=== DW8XLCE Launch.exe Ghidra Analysis Summary ===");
            pw.println("Program: " + currentProgram.getName());
            pw.println("ImageBase: " + currentProgram.getImageBase());
            pw.println("Total Functions: " + totalFuncs + " (Internal: " + internalFuncs + ")");
            pw.println("Resolved Switch Tables (computed jumps >=2 targets): " + switchTables);
            pw.println("External refs into .bind section: " + bindRefs.size());
            for (int i = 0; i < Math.min(bindRefs.size(), 30); i++) {
                pw.println("  .bind ref: " + bindRefs.get(i));
            }
            pw.println();
            pw.println("=== Critical API Xrefs ===");

            for (String api : targetApis) {
                Set<String> seenLines = new LinkedHashSet<>();
                List<Function> apiCallers = new ArrayList<>();
                Set<Address> seenCallerEntry = new HashSet<>();

                SymbolIterator si = st.getSymbols(api);
                while (si.hasNext()) {
                    Symbol sym = si.next();
                    Address symAddr = sym.getAddress();
                    // Direct references to IAT/external symbol AND thunks pointing to it
                    List<Address> targets = new ArrayList<>();
                    targets.add(symAddr);
                    for (Reference r : rm.getReferencesTo(symAddr)) {
                        Function maybeThunk = fm.getFunctionContaining(r.getFromAddress());
                        if (maybeThunk != null && maybeThunk.isThunk()) {
                            targets.add(maybeThunk.getEntryPoint());
                        }
                    }
                    for (Address t : targets) {
                        for (Reference ref : rm.getReferencesTo(t)) {
                            Address from = ref.getFromAddress();
                            Function caller = fm.getFunctionContaining(from);
                            if (caller != null && caller.isThunk()) continue;
                            String cname = (caller != null) ? caller.getName() : "<no_func>";
                            String cva = (caller != null) ? ("0x" + Long.toHexString(caller.getEntryPoint().getOffset())) : "none";
                            seenLines.add(String.format("  callsite=%s caller=%s (%s) [%s]", from, cname, cva, ref.getReferenceType()));
                            if (caller != null && decompApis.contains(api) && !seenCallerEntry.contains(caller.getEntryPoint())) {
                                seenCallerEntry.add(caller.getEntryPoint());
                                apiCallers.add(caller);
                            }
                        }
                    }
                }
                pw.printf("%s: %d xrefs (%d unique callers)%n", api, seenLines.size(), apiCallers.size());
                for (String line : seenLines) {
                    pw.println(line);
                }
                if (decompApis.contains(api)) {
                    callersToDecompile.put(api, apiCallers);
                }
            }
        }

        // 5. Decompile key callers
        DecompInterface decomp = new DecompInterface();
        decomp.openProgram(currentProgram);
        File decompFile = new File(outDir, "dw8_key_decompiled.txt");
        try (PrintWriter pw = new PrintWriter(new FileWriter(decompFile))) {
            for (Map.Entry<String, List<Function>> entry : callersToDecompile.entrySet()) {
                String api = entry.getKey();
                List<Function> callers = entry.getValue();
                pw.println("============================================================");
                pw.printf("API: %s (%d unique callers, showing up to 10)%n", api, callers.size());
                pw.println("============================================================");
                int limit = Math.min(callers.size(), 10);
                for (int i = 0; i < limit; i++) {
                    Function f = callers.get(i);
                    pw.printf("--- Caller %s @ 0x%08x (size=%d) ---%n",
                        f.getName(), f.getEntryPoint().getOffset(), f.getBody().getNumAddresses());
                    DecompileResults res = decomp.decompileFunction(f, 30, monitor);
                    if (res != null && res.decompileCompleted() && res.getDecompiledFunction() != null) {
                        String c = res.getDecompiledFunction().getC();
                        if (c.length() > 5000) c = c.substring(0, 5000) + "\n/* ... truncated ... */\n";
                        pw.println(c);
                    } else {
                        pw.println("/* decompile failed */");
                    }
                }
            }
        }

        println(String.format("[DW8Recomp] Done! InternalFuncs=%d SwitchTables=%d BindRefs=%d",
            internalFuncs, switchTables, bindRefs.size()));
    }
}
