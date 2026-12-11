// Exports every function as address,name,size for XRC's function_map.csv.
//
// XRC expects a header line, then one CSV record per function where column 0 is
// the address in hex and column 2 is the size in decimal bytes
// (work/xrc/src/data.odin, load_tables).
//
// Addresses are the same virtual addresses XRC uses for a PE image: its loader
// places sections at ImageBase + VirtualAddress, so a Ghidra address of
// 0x00401000 is written verbatim.
//
// Sizes are taken to the next function's entry, not from Ghidra's body: a body
// can stop before a shared epilogue, and xrc then emits a "falls through to
// <addr>" trampoline into the middle of it, which fails at run time. Padding
// between functions becomes int3 in the translation, which is harmless.
//
// Usage (headless):
//   analyzeHeadless <projectDir> <projectName> -import <exe> \
//     -scriptPath tools/ghidra -postScript ExportFunctionMap.java <out.csv>

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;

public class ExportFunctionMap extends GhidraScript {

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 1) {
            printerr("ExportFunctionMap: pass the output CSV path as the first script argument");
            return;
        }

        File out = new File(args[0]);
        File parent = out.getParentFile();
        if (parent != null) {
            parent.mkdirs();
        }

        long base = currentProgram.getImageBase().getOffset();
        FunctionManager functions = currentProgram.getFunctionManager();

        List<Function> all = new ArrayList<>();
        int thunks = 0;
        for (Function f : functions.getFunctions(true)) {
            if (f.isThunk()) {
                thunks++;
                continue;
            }
            all.add(f);
        }
        all.sort(Comparator.comparing(Function::getEntryPoint));

        int written = 0;

        try (PrintWriter w = new PrintWriter(new BufferedWriter(new FileWriter(out)))) {
            w.println("address,name,size");
            for (int i = 0; i < all.size(); i++) {
                Function f = all.get(i);
                long start = f.getEntryPoint().getOffset();

                long body = f.getBody() == null ? 1 : f.getBody().getNumAddresses();
                long end = i + 1 < all.size()
                    ? all.get(i + 1).getEntryPoint().getOffset()
                    : start + body;

                long size = end - start;
                // Guard against a runaway span (data mislabelled as a function).
                if (size <= 0 || size > 0x40000) {
                    size = body;
                }

                String name = f.getName().replace(',', '_');
                w.printf("0x%08x,%s,%d%n", start, name, size);
                written++;
            }
        }

        println("ExportFunctionMap: wrote " + written + " functions to " + out.getAbsolutePath()
            + " (" + thunks + " thunks skipped), image base 0x" + Long.toHexString(base));
    }
}
