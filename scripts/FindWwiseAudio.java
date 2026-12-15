// Locate Audiokinetic Wwise PE exports, RTTI vtables, FNV-1-32 hashers, audio strings,
// and WASAPI/XAudio2 sink GUIDs in EliteDangerous64.exe for EDMP (Elite Dangerous Music Player).
//
// Compatible with Ghidra 10.x, 11.x, and 12.x (uses listing.getDefinedData instead of
// deprecated DefinedDataIterator.definedStrings).
//
// Usage:
//   - Ghidra GUI: Script Manager -> Run FindWwiseAudio.java
//   - Headless:   analyzeHeadless <proj> <name> -process EliteDangerous64.exe -noanalysis -postScript FindWwiseAudio.java
//
//@category EliteDangerous.EDMP
//@author EDMP Tooling
//@keybinding
//@menupath
//@toolbar

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSet;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.listing.Listing;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.Symbol;
import ghidra.program.model.symbol.SymbolIterator;
import ghidra.program.model.symbol.SymbolTable;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

public class FindWwiseAudio extends GhidraScript {

    private static final long FNV1_32_BASIS = 0x811C9DC5L;
    private static final long FNV1_32_PRIME = 0x01000193L;

    private static final byte[] GUID_MMDEVICE_ENUMERATOR = new byte[] {
        (byte)0x95, (byte)0x03, (byte)0xDE, (byte)0xBC,
        (byte)0x2F, (byte)0xE5, (byte)0x7C, (byte)0x46,
        (byte)0x8E, (byte)0x3D, (byte)0xC4, (byte)0x57,
        (byte)0x92, (byte)0x91, (byte)0x69, (byte)0x2E
    };

    private static final byte[] GUID_IAUDIO_CLIENT = new byte[] {
        (byte)0x4C, (byte)0xAD, (byte)0xB9, (byte)0x1C,
        (byte)0xFA, (byte)0xDB, (byte)0x32, (byte)0x4C,
        (byte)0xB1, (byte)0x78, (byte)0xC2, (byte)0xF5,
        (byte)0x68, (byte)0xA7, (byte)0x03, (byte)0xB2
    };

    // Key Wwise exports required by EDMP
    private static final String[] KEY_EXPORT_KEYWORDS = new String[] {
        "RegisterPlugin@",
        "PlaySourcePlugin@",
        "StopSourcePlugin@",
        "LoadBankMemoryCopy@",
        "LoadBankMemoryView@",
        "UnloadBank@",
        "PostEvent@",
        "GetIDFromString@",
        "RegisterGameObj@",
        "SetPosition@",
        "SetGameObjectAuxSendValues@",
        "SetBusEffect@",
        "SetRTPCValue@",
        "SetState@",
        "SetSwitch@",
        "IsInitialized@SoundEngine@",
        "GetAudioSettings@",
        "RegisterBusVolumeCallback@",
        "RegisterBusMeteringCallback@"
    };

    private static final String[] PRIORITY_RTTI_PATTERNS = new String[] {
        "CAkVPLMixBusNode",
        "CAkVPLFinalMixNode",
        "CAkBus",
        "CAkAudioMgr",
        "CAkAudioInput",
        "AkAudioInput",
        "IAkSourcePlugin",
        "IAkInPlaceEffectPlugin",
        "IAkOutOfPlaceEffectPlugin",
        "IAkEffectPlugin",
        "IAkPlugin"
    };

    private Address imageBase;
    private Memory memory;
    private Listing listing;

    @Override
    protected void run() throws Exception {
        imageBase = currentProgram.getImageBase();
        memory = currentProgram.getMemory();
        listing = currentProgram.getListing();

        println("=========================================================================");
        println("  FindWwiseAudio.java — EDMP Wwise Audio Recon (v2)");
        println("  Program:    " + currentProgram.getName());
        println("  ImageBase:  " + imageBase);
        println("=========================================================================");

        scanWwiseExports();
        scanWwiseRtti();
        scanFnv1HashFunctions();
        scanAudioSinkGuidsAndImports();

        println("\n=========================================================================");
        println("  Recon complete.");
        println("=========================================================================");
    }

    private void scanWwiseExports() {
        println("\n[1/4] Scanning PE Export Table for Wwise (AK::*) symbols...");
        SymbolTable symTab = currentProgram.getSymbolTable();
        SymbolIterator it = symTab.getAllSymbols(true);

        List<Symbol> allAkExports = new ArrayList<>();
        List<Symbol> keyExports = new ArrayList<>();

        while (it.hasNext() && !monitor.isCancelled()) {
            Symbol sym = it.next();
            if (!sym.isExternalEntryPoint()) {
                continue;
            }
            String name = sym.getName();
            if (name.contains("AK@@") || name.contains("Wwise") || name.contains("AudioInput")) {
                allAkExports.add(sym);
                for (String kw : KEY_EXPORT_KEYWORDS) {
                    if (name.contains(kw)) {
                        keyExports.add(sym);
                        break;
                    }
                }
            }
        }

        allAkExports.sort(Comparator.comparing(Symbol::getName));
        keyExports.sort(Comparator.comparing(Symbol::getName));

        println(String.format("  Total Wwise PE exports: %d | Key EDMP-required exports: %d",
                allAkExports.size(), keyExports.size()));
        for (Symbol sym : keyExports) {
            println(String.format("  [KEY EXPORT] RVA=%s  %s", fmtRva(sym.getAddress()), sym.getName()));
        }
    }

    private void scanWwiseRtti() throws Exception {
        println("\n[2/4] Scanning MSVC RTTI TypeDescriptors for Wwise classes...");

        byte[] rttiPrefix = ".?AV".getBytes(StandardCharsets.US_ASCII);
        List<RttiHit> hits = new ArrayList<>();

        for (MemoryBlock block : memory.getBlocks()) {
            if (!block.isInitialized() || block.isExecute()) {
                continue;
            }
            Address cursor = block.getStart();
            Address end = block.getEnd();

            while (cursor != null && cursor.compareTo(end) <= 0 && !monitor.isCancelled()) {
                Address found = memory.findBytes(cursor, end, rttiPrefix, null, true, monitor);
                if (found == null) break;
                String mangled = readAsciiZ(found, 256);
                if (mangled != null && isWwiseRttiName(mangled)) {
                    Address typeDescAddr = found.subtract(0x10);
                    List<Address> vtables = resolveVtablesFromTypeDesc(typeDescAddr);
                    hits.add(new RttiHit(mangled, typeDescAddr, vtables, isPriorityRtti(mangled)));
                }
                cursor = found.add(4);
            }
        }

        hits.sort(Comparator.comparing(h -> h.name));
        println(String.format("  Found %d Wwise RTTI descriptors.", hits.size()));
        for (RttiHit hit : hits) {
            String tag = hit.priority ? "[PRIORITY]" : "          ";
            println(String.format("  %s %-48s TypeDesc RVA=%s", tag, hit.name, fmtRva(hit.typeDescAddr)));
            for (Address vt : hit.vtables) {
                println(String.format("             -> vtable RVA=%s (%s)", fmtRva(vt), summarizeVtableSlots(vt, 6)));
            }
        }
    }

    private boolean isWwiseRttiName(String mangled) {
        return mangled.contains("CAk")
            || mangled.contains("IAk")
            || mangled.contains("AkAudio")
            || mangled.contains("AkSound")
            || mangled.contains("AkFX")
            || mangled.contains("AK@@");
    }

    private boolean isPriorityRtti(String mangled) {
        for (String p : PRIORITY_RTTI_PATTERNS) {
            if (mangled.contains(p)) return true;
        }
        return false;
    }

    private List<Address> resolveVtablesFromTypeDesc(Address typeDescAddr) {
        List<Address> vtables = new ArrayList<>();
        for (Reference ref : getReferencesTo(typeDescAddr)) {
            Address colStart = ref.getFromAddress().subtract(0x0C);
            for (Reference colRef : getReferencesTo(colStart)) {
                Address vtableStart = colRef.getFromAddress().add(8);
                if (!vtables.contains(vtableStart)) {
                    vtables.add(vtableStart);
                }
            }
        }
        return vtables;
    }

    private String summarizeVtableSlots(Address vtableStart, int maxSlots) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < maxSlots; i++) {
            try {
                long fnAddrVal = memory.getLong(vtableStart.add((long) i * 8));
                Address fnAddr = toAddr(fnAddrVal);
                MemoryBlock blk = memory.getBlock(fnAddr);
                if (blk == null || !blk.isExecute()) break;
                if (i > 0) sb.append(", ");
                sb.append("[").append(i).append("]=").append(fmtRva(fnAddr));
            } catch (Exception e) {
                break;
            }
        }
        return sb.length() == 0 ? "unreadable" : sb.toString();
    }

    private void scanFnv1HashFunctions() {
        println("\n[3/4] Checking FNV-1-32 hashers in .text (fallback verification)...");
        AddressSet execSet = new AddressSet();
        for (MemoryBlock block : memory.getBlocks()) {
            if (block.isExecute() && block.isInitialized()) {
                execSet.add(block.getStart(), block.getEnd());
            }
        }

        Map<Address, Integer> flagsByFunc = new LinkedHashMap<>();
        Set<Function> bothFuncs = new LinkedHashSet<>();
        InstructionIterator it = listing.getInstructions(execSet, true);
        while (it.hasNext() && !monitor.isCancelled()) {
            Instruction instr = it.next();
            for (int i = 0; i < instr.getNumOperands(); i++) {
                Scalar sc = instr.getScalar(i);
                if (sc == null) continue;
                long val = sc.getUnsignedValue() & 0xFFFFFFFFL;
                if (val == FNV1_32_BASIS || val == FNV1_32_PRIME) {
                    Function fn = getFunctionContaining(instr.getAddress());
                    if (fn == null) continue;
                    int bit = (val == FNV1_32_BASIS) ? 1 : 2;
                    int next = flagsByFunc.getOrDefault(fn.getEntryPoint(), 0) | bit;
                    flagsByFunc.put(fn.getEntryPoint(), next);
                    if (next == 3) bothFuncs.add(fn);
                }
            }
        }
        println(String.format("  Functions with both FNV-1-32 basis & prime: %d", bothFuncs.size()));
    }

    private void scanAudioSinkGuidsAndImports() throws Exception {
        println("\n[4/4] Scanning WASAPI GUIDs & audio-related external imports...");
        findGuidReferences("CLSID_MMDeviceEnumerator", GUID_MMDEVICE_ENUMERATOR);
        findGuidReferences("IID_IAudioClient", GUID_IAUDIO_CLIENT);

        List<String> audioImports = new ArrayList<>();
        SymbolIterator extIt = currentProgram.getSymbolTable().getExternalSymbols();
        while (extIt.hasNext() && !monitor.isCancelled()) {
            Symbol sym = extIt.next();
            String ns = sym.getParentNamespace() != null
                    ? sym.getParentNamespace().getName().toLowerCase(Locale.ROOT) : "";
            String name = sym.getName();
            if (ns.contains("xaudio") || ns.contains("dsound") || ns.contains("winmm")
                    || ns.contains("mmdevapi") || ns.contains("avrt")
                    || name.toLowerCase(Locale.ROOT).contains("audio")) {
                audioImports.add(ns + "!" + name);
            }
        }
        Collections.sort(audioImports);
        println(String.format("  Audio-related imports: %d", audioImports.size()));
        for (int i = 0; i < Math.min(audioImports.size(), 25); i++) {
            println("    " + audioImports.get(i));
        }
    }

    private void findGuidReferences(String label, byte[] guidBytes) throws Exception {
        for (MemoryBlock block : memory.getBlocks()) {
            if (!block.isInitialized() || block.isExecute()) continue;
            Address cursor = block.getStart();
            Address end = block.getEnd();
            while (cursor != null && cursor.compareTo(end) <= 0 && !monitor.isCancelled()) {
                Address found = memory.findBytes(cursor, end, guidBytes, null, true, monitor);
                if (found == null) break;
                Reference[] refs = getReferencesTo(found);
                println(String.format("  [GUID] %-26s RVA=%s  xrefs=%d", label, fmtRva(found), refs.length));
                cursor = found.add(16);
            }
        }
    }

    private String fmtRva(Address addr) {
        return String.format("0x%08X", addr.subtract(imageBase));
    }

    private String readAsciiZ(Address addr, int maxLen) {
        try {
            byte[] buf = new byte[maxLen];
            int n = memory.getBytes(addr, buf);
            int len = 0;
            while (len < n && buf[len] != 0) {
                int c = buf[len] & 0xFF;
                if (c < 0x20 || c > 0x7E) return null;
                len++;
            }
            if (len < 4) return null;
            return new String(buf, 0, len, StandardCharsets.US_ASCII);
        } catch (Exception e) {
            return null;
        }
    }

    private static class RttiHit {
        final String name;
        final Address typeDescAddr;
        final List<Address> vtables;
        final boolean priority;

        RttiHit(String name, Address typeDescAddr, List<Address> vtables, boolean priority) {
            this.name = name;
            this.typeDescAddr = typeDescAddr;
            this.vtables = vtables;
            this.priority = priority;
        }
    }
}
