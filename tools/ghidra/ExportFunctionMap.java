// Exports every function as address,name,size for XRC's function_map.csv.
//
// XRC expects a header line, then one CSV record per function where column 0 is
// the address in hex and column 2 is the size in decimal bytes
// (work/xrc/src/data.odin, load_tables).
//
// Addresses are the same virtual addresses XRC uses for a PE image: its loader
// places sections at ImageBase + VirtualAddress and sets the entry point to
// ImageBase + AddressOfEntryPoint (data.odin, load_pe), so a Ghidra address of
// 0x00401000 is written verbatim as 0x00401000.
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

        int written = 0;
        int thunks = 0;

        try (PrintWriter w = new PrintWriter(new BufferedWriter(new FileWriter(out)))) {
            w.println("address,name,size");
            for (Function f : functions.getFunctions(true)) {
                if (f.isThunk()) {
                    thunks++;
                    continue;
                }
                Address entry = f.getEntryPoint();
                long size = f.getBody() == null ? 0 : f.getBody().getNumAddresses();
                String name = f.getName();
                if (name.indexOf(',') >= 0) {
                    name = name.replace(',', '_');
                }
                w.printf("0x%08x,%s,%d%n", entry.getOffset(), name, size);
                written++;
            }
        }

        println("ExportFunctionMap: wrote " + written + " functions to " + out.getAbsolutePath()
            + " (" + thunks + " thunks skipped), image base 0x" + Long.toHexString(base));
    }
}
