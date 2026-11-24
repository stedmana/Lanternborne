// SPDX-License-Identifier: GPL-3.0-or-later
// Ported from Lantern Engine by Awaken (engine/start/assets.cpp: PrepareEffectFixes, PrepareJumpKey,
// PrepareLamp2Lamp), changed for the Android app (Java, cached by file size and time).
package com.ducvd89.bloodborne;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.Consumer;
import java.util.zip.DataFormatException;
import java.util.zip.Deflater;
import java.util.zip.Inflater;

/** Content made from the player's own game files and laid under the mods (first layers of the overlay,
 *  ModLoader.buildOverlay): nothing of the game is shipped, every input and output is checked by SHA-256.
 *
 *  - Ebrietas effect fix: frpg_sfxbnd_m24_02 and m29a get the m36 effect f001454436.fxr as f001251720.fxr (the
 *    "rock pile-up" trail of Ebrietas's attack).
 *  - Jump on its own button: c0000.hks, L3 jumps and the dodge button always dodges.
 *  - Lamp2Lamp (and its warps to bosses) by Disschorde (https://www.nexusmods.com/bloodborne/mods/455): an L2LP
 *    delta (Lantern's tools/make_lamp2lamp.py) applied to the player's 1.09 files.
 *
 *  Each one is a folder with dvdroot_ps4 inside under `cache`, made once and kept while its inputs keep their size
 *  and time. No Android classes, so it is tested on a desktop JDK. */
final class ContentFixes {
    private ContentFixes() {}

    /** A content problem: the message is logged and that item stays off. */
    static final class FixError extends IOException { FixError(String message) { super(message); } }

    /** What to make (bbport.ini: effect_fix_ebrietas, jump_button, lamp2lamp). */
    static final class Options {
        boolean effectFix = true, jumpButton = false;
        /** 0 off, 1 Lamp2Lamp, 2 Lamp2Lamp with warps to bosses. */
        int lamp2lamp = 0;
        /** Folders searched for lamp2lamp.bin and lamp2lamp-bosses.bin, in order. */
        List<File> patchFolders = new ArrayList<>();
    }
    /** The layers to merge under the mods, and The Hunter's Dream ruleset tokens of what was applied. */
    static final class Result {
        final List<ModLoader.Layer> layers = new ArrayList<>();
        final List<String> rulesetTokens = new ArrayList<>();
    }

    static final String LAMP2LAMP = "lamp2lamp.bin", LAMP2LAMP_BOSSES = "lamp2lamp-bosses.bin";
    /** Raised when the made files would differ for the same inputs: the cached ones are made again. */
    private static final String VERSION = "1";

    /** Makes (or finds made) every chosen item. Never throws: an item that cannot be made is logged and left out. */
    static Result prepare(File game, File cache, Options options, Consumer<String> log) {
        Result result = new Result();
        File effects = new File(cache, "effect-fixes"), jump = new File(cache, "jump-key");
        File l2l = new File(cache, "lamp2lamp"), l2lBosses = new File(cache, "lamp2lamp-bosses");
        if (options.effectFix) {
            try {
                List<String> notes = new ArrayList<>();
                int fixed = effectFixes(game, effects, notes);
                for (String n : notes) log.accept("Content: Ebrietas effect fix: " + n);
                if (fixed > 0) {
                    result.layers.add(new ModLoader.Layer("Ebrietas effect fix", effects));
                    log.accept("Content: Ebrietas effect fix on (" + fixed + " effect files)");
                }
            } catch (IOException | RuntimeException e) {
                FsUtil.deleteTree(effects);
                log.accept("Content: Ebrietas effect fix off: " + e.getMessage());
            }
        } else FsUtil.deleteTree(effects);
        if (options.jumpButton) {
            try {
                String note = jumpKey(game, jump);
                if (note == null) {
                    result.layers.add(new ModLoader.Layer("Jump on its own button", jump));
                    log.accept("Content: jump on its own button (L3) on");
                } else log.accept("Content: jump on its own button off: " + note);
            } catch (IOException | RuntimeException e) {
                FsUtil.deleteTree(jump);
                log.accept("Content: jump on its own button off: " + e.getMessage());
            }
        } else FsUtil.deleteTree(jump);
        if (options.lamp2lamp > 0) {
            boolean bosses = options.lamp2lamp >= 2;
            try {
                File core = findPatch(LAMP2LAMP, options.patchFolders);
                File boss = bosses ? findPatch(LAMP2LAMP_BOSSES, options.patchFolders) : null;
                if (core == null || (bosses && boss == null))
                    throw new FixError((core == null ? LAMP2LAMP : LAMP2LAMP_BOSSES) + " is missing (put it in the mods folder)");
                lamp2lamp(game, core, l2l);
                if (bosses) lamp2lamp(game, boss, l2lBosses);
                else FsUtil.deleteTree(l2lBosses);
                result.layers.add(new ModLoader.Layer("Lamp2Lamp", l2l));
                if (bosses) result.layers.add(new ModLoader.Layer("Lamp2Lamp: warp to bosses", l2lBosses));
                // Lantern Engine's ruleset tokens (start/online_rules.h): the switch the player chose.
                result.rulesetTokens.add(bosses ? "patch.lamp2lamp-bosses" : "patch.lamp2lamp");
                log.accept("Content: Lamp2Lamp by Disschorde on" + (bosses ? ", with warps to bosses" : ""));
            } catch (IOException | RuntimeException e) {
                log.accept("Content: Lamp2Lamp off: " + e.getMessage());
            }
        }
        return result;
    }

    /** `name` in the first of `folders` that has it, else null. */
    static File findPatch(String name, List<File> folders) {
        for (File folder : folders) {
            if (folder == null) continue;
            File f = FsUtil.child(folder, name);
            if (f.isFile()) return f;
        }
        return null;
    }

    // ---- bytes ----

    static String sha256(byte[] data) { return sha256(data, 0, data.length); }
    static String sha256(byte[] data, int offset, int length) {
        MessageDigest d = digest();
        d.update(data, offset, length);
        return hex(d.digest());
    }
    static MessageDigest digest() {
        try { return MessageDigest.getInstance("SHA-256"); }
        catch (NoSuchAlgorithmException e) { throw new IllegalStateException(e); }
    }
    static String hex(byte[] bytes) {
        StringBuilder s = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) s.append(Character.forDigit((b >> 4) & 15, 16)).append(Character.forDigit(b & 15, 16));
        return s.toString();
    }
    private static byte[] fromHex(String hex) {
        byte[] out = new byte[hex.length() / 2];
        for (int i = 0; i < out.length; ++i) out[i] = (byte)Integer.parseInt(hex.substring(2 * i, 2 * i + 2), 16);
        return out;
    }
    private static long bigEndian32(byte[] b, int at) {
        return (b[at] & 0xffL) << 24 | (b[at + 1] & 0xffL) << 16 | (b[at + 2] & 0xffL) << 8 | (b[at + 3] & 0xffL);
    }
    private static void putBigEndian32(byte[] b, int at, long v) {
        for (int i = 0; i < 4; ++i) b[at + i] = (byte)(v >> (24 - 8 * i));
    }
    private static ByteBuffer le(byte[] b) { return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN); }
    private static boolean startsWith(byte[] b, int at, String ascii) {
        if (at < 0 || at + ascii.length() > b.length) return false;
        for (int i = 0; i < ascii.length(); ++i) if (b[at + i] != (byte)ascii.charAt(i)) return false;
        return true;
    }

    // ---- DCX (DFLT): the game's zlib container ----

    private static final String DCX_HEADER = "44435800000100000000001800000024000000440000004c"
        + "4443530000000000000000004443500044464c5400000020"
        + "09000000000000000000000000000000000001014443410000000008";
    private static final long DCX_LARGEST = 32L << 20;

    /** The content of a DCX file (anything else as it is). */
    static byte[] dcxUnpack(byte[] data) throws FixError {
        if (!startsWith(data, 0, "DCX\0")) return data;
        if (data.length < 0x4c || !startsWith(data, 0x28, "DFLT")) throw new FixError("Unsupported DCX format");
        int dca = -1;
        for (int i = 0x2c; i + 4 <= data.length; ++i) if (startsWith(data, i, "DCA\0")) { dca = i; break; }
        if (dca < 0 || dca + 8 > data.length) throw new FixError("DCX without a valid DCA header");
        long begin = dca + bigEndian32(data, dca + 4), size = bigEndian32(data, 0x1c);
        if (begin < dca + 8 || begin >= data.length || size == 0 || size > DCX_LARGEST) throw new FixError("Invalid DCX header");
        byte[] raw = new byte[(int)size + 1];
        Inflater z = new Inflater();
        int made = 0;
        boolean finished;
        int leftOver;
        try {
            z.setInput(data, (int)begin, data.length - (int)begin);
            while (!z.finished() && made < raw.length) {
                int n = z.inflate(raw, made, raw.length - made);
                if (n == 0 && (z.needsInput() || z.needsDictionary())) break;
                made += n;
            }
            finished = z.finished();
            leftOver = z.getRemaining();
        } catch (DataFormatException e) {
            throw new FixError("Invalid DCX compressed data");
        } finally { z.end(); }
        if (!finished || made != size || leftOver != 0) throw new FixError("Invalid DCX compressed data or size");
        return Arrays.copyOf(raw, (int)size);
    }

    /** `raw` as a DCX file (zlib level 9, as Lantern packs it). */
    static byte[] dcxPack(byte[] raw) {
        Deflater z = new Deflater(9);
        ByteArrayOutputStream packed = new ByteArrayOutputStream(raw.length / 2 + 1024);
        try {
            z.setInput(raw);
            z.finish();
            byte[] buffer = new byte[1 << 16];
            while (!z.finished()) packed.write(buffer, 0, z.deflate(buffer));
        } finally { z.end(); }
        byte[] header = fromHex(DCX_HEADER);
        putBigEndian32(header, 0x1c, raw.length);
        putBigEndian32(header, 0x20, packed.size());
        byte[] out = Arrays.copyOf(header, header.length + packed.size());
        byte[] body = packed.toByteArray();
        System.arraycopy(body, 0, out, header.length, body.length);
        return out;
    }

    // ---- BND4 binders (the effect binders) ----

    private static final int BND4_ENTRY = 0x24;
    static final class BinderEntry {
        final int header, offset, size; final String name;
        BinderEntry(int header, int offset, int size, String name) { this.header = header; this.offset = offset; this.size = size; this.name = name; }
    }
    static List<BinderEntry> binderEntries(byte[] b) throws FixError {
        ByteBuffer l = le(b);
        if (b.length < 0x40 || !startsWith(b, 0, "BND4") || l.getLong(0x20) != BND4_ENTRY || b[0x30] != 1 || b[0x31] != 0x74)
            throw new FixError("Unexpected effect binder layout");
        int count = l.getInt(0x0c);
        if (count < 0 || 0x40 + (long)count * BND4_ENTRY > b.length) throw new FixError("Unexpected effect binder layout");
        List<BinderEntry> entries = new ArrayList<>();
        for (int i = 0; i < count; ++i) {
            int at = 0x40 + i * BND4_ENTRY;
            long packed = l.getLong(at + 8), unpacked = l.getLong(at + 16);
            long offset = l.getInt(at + 24) & 0xffffffffL;
            int nameAt = l.getInt(at + 32);
            if (packed != unpacked || packed < 0 || offset + packed > b.length || nameAt < 0 || nameAt >= b.length)
                throw new FixError("Unexpected effect binder entry");
            StringBuilder name = new StringBuilder();
            for (int p = nameAt; p + 1 < b.length && (b[p] != 0 || b[p + 1] != 0); p += 2) {
                char c = b[p + 1] != 0 ? '?' : (char)(b[p] & 0xff);
                if (c == '\\' || c == '/') name.setLength(0);
                else name.append(c);
            }
            entries.add(new BinderEntry(at, (int)offset, (int)packed, name.toString()));
        }
        return entries;
    }
    static byte[] binderFile(byte[] b, String name) throws FixError {
        for (BinderEntry e : binderEntries(b))
            if (e.name.equals(name)) return Arrays.copyOfRange(b, e.offset, e.offset + e.size);
        throw new FixError(name + " is not in the effect binder");
    }
    /** The binder with `name`'s data replaced by `data` (appended, 16-byte aligned). */
    static byte[] replaceBinderFile(byte[] b, String name, byte[] data) throws FixError {
        BinderEntry found = null;
        int matches = 0;
        for (BinderEntry e : binderEntries(b)) if (e.name.equals(name)) { if (found == null) found = e; ++matches; }
        if (found == null || matches != 1) throw new FixError(name + " is not in the effect binder once");
        long offset = (b.length + 15L) & ~15L;
        if (offset + data.length > 0xffffffffL || offset + data.length > Integer.MAX_VALUE - 16) throw new FixError("effect binder too large");
        byte[] out = Arrays.copyOf(b, (int)offset + data.length);
        System.arraycopy(data, 0, out, (int)offset, data.length);
        ByteBuffer l = le(out);
        l.putLong(found.header + 8, data.length);
        l.putLong(found.header + 16, data.length);
        l.putInt(found.header + 24, (int)offset);
        return out;
    }

    // ---- files ----

    /** game/<relative> with each part matched case-insensitively (FsUtil.child). */
    static File gameFile(File game, String relative) {
        File f = game;
        for (String part : relative.split("/")) if (!part.isEmpty()) f = FsUtil.child(f, part);
        return f;
    }
    /** "size:time" of a file, "missing" when it is not one: what the cached content is checked by. */
    static String stamp(File f) { return f.isFile() ? f.length() + ":" + f.lastModified() : "missing"; }
    private static String readStamp(File f) {
        try { String s = SafeWrite.readText(f); return s == null ? "" : s.trim(); }
        catch (IOException e) { return ""; }
    }
    private static void writeFile(File destination, byte[] data) throws IOException {
        File parent = destination.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) throw new IOException("Cannot create " + parent);
        File temporary = new File(destination.getPath() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(temporary)) { out.write(data); }
        catch (IOException e) { temporary.delete(); throw e; }
        if (!temporary.renameTo(destination)) { temporary.delete(); throw new IOException("Cannot write " + destination); }
    }

    // ---- Ebrietas effect fix ----

    static final String EFFECT_SOURCE = "dvdroot_ps4/sfx/frpg_sfxbnd_m36.ffxbnd.dcx";
    static final String EFFECT_SOURCE_NAME = "f001454436.fxr";
    static final String EFFECT_SOURCE_SHA = "990644087f325191d34fd2f4b633a9f7c6a63ce9d71786c4289a7cae5cdfb4e0";
    static final String EFFECT_NAME = "f001251720.fxr";
    static final String EFFECT_SHA = "988c55ba0f689bc0b4f8e7a9f9b184ef8cd9bcd4601b2c925387ff5ce3fc9f0b";
    /** {binder, packed sha, unpacked sha, fixed (unpacked) sha}: the 1.09 files and the verified results. */
    static final String[][] EFFECT_FIXES = {
        {"dvdroot_ps4/sfx/frpg_sfxbnd_m24_02.ffxbnd.dcx", "6cab7031c5fafba95ed71c4ddb86e590b77b2d669988e8b53bed159e1dbc1015",
         "b0bd083145a753a667c4021a3f817879646b1f8b84201e2774daa17e1c5b0e99",
         "fae6b9639fb02b34188a3dd262b2695f7667812749f984f1eb2fd2ab298a9e9b"},
        {"dvdroot_ps4/sfx/frpg_sfxbnd_m29a.ffxbnd.dcx", "0466ebd7125cc705e341cab18e18c3d1282000a8d54b0628d47da992daed0fd6",
         "085f2d3d60d54e50fa981c7aad89ca42f47b3a733a78b40ee98f572883ce122b",
         "8348b2b7f110feb7ca0a444e8331886b85fe24ba422b8b9909cdc5d551ffcb07"},
    };

    /** Makes the fixed binders under `root` (dvdroot_ps4/sfx/...); returns how many there are. A binder that is
     *  not the 1.09 file is left as it is (a note), and its old fixed copy removed. */
    static int effectFixes(File game, File root, List<String> notes) throws IOException {
        byte[] replacement = null;
        int fixed = 0;
        File source = gameFile(game, EFFECT_SOURCE);
        for (String[] fix : EFFECT_FIXES) {
            File input = gameFile(game, fix[0]), destination = new File(root, fix[0]);
            File stampFile = new File(root, input.getName() + ".stamp"); // beside dvdroot_ps4: not a game file
            String name = input.getName();
            if (!input.isFile()) { FsUtil.deleteTree(destination); stampFile.delete(); continue; }
            String key = VERSION + " " + stamp(input) + " " + stamp(source);
            if (destination.isFile() && key.equals(readStamp(stampFile))) { ++fixed; continue; }
            FsUtil.deleteTree(destination);
            stampFile.delete();
            byte[] packed = Files.readAllBytes(input.toPath());
            byte[] raw = null;
            if (!sha256(packed).equals(fix[1])) {
                raw = dcxUnpack(packed);
                if (!sha256(raw).equals(fix[2])) {
                    notes.add(name + " is not the 1.09 file (a mod changes it): left as it is");
                    continue;
                }
            }
            if (raw == null) raw = dcxUnpack(packed);
            packed = null;
            if (!sha256(binderFile(raw, EFFECT_NAME)).equals(EFFECT_SHA)) throw new FixError("Unexpected " + EFFECT_NAME + " in " + name);
            if (replacement == null) {
                if (!source.isFile()) throw new FixError(EFFECT_SOURCE + " is missing from the game");
                replacement = binderFile(dcxUnpack(Files.readAllBytes(source.toPath())), EFFECT_SOURCE_NAME);
                if (!sha256(replacement).equals(EFFECT_SOURCE_SHA)) throw new FixError("Unexpected " + EFFECT_SOURCE_NAME);
            }
            byte[] result = replaceBinderFile(raw, EFFECT_NAME, replacement);
            raw = null;
            if (!sha256(result).equals(fix[3])) throw new FixError(name + " does not match the verified result");
            writeFile(destination, dcxPack(result));
            SafeWrite.write(stampFile, key + "\n");
            ++fixed;
        }
        return fixed;
    }

    // ---- Jump on its own button ----

    static final String JUMP_SCRIPT = "dvdroot_ps4/action/script/c0000.hks";
    static final String JUMP_INPUT_SHA = "335a1af801d4f2108fc77d347593a2ca65a43f5dd6e23348f47d953606d34c59";
    static final String JUMP_OUTPUT_SHA = "026275a6d3fef4830ee765698abb1658a747a0f5c9a0246ffe9ec8b28cef9bdf";
    private static final int JUMP_SITE = 0x1e450, SPRINT_SITE = 0x1e48c;
    private static final byte[] JUMP_OLD = {(byte)0xb6, 0x00, 0x4d, 0x02, (byte)0x98, 0x00, 0x4e, 0x14};
    private static final byte[] JUMP_NEW = {0x32, 0x00, 0x1a, 0x02, 0x50, 0x05, 0x26, 0x02};
    private static final byte[] SPRINT_OLD = {0x39, 0x00, 0x0b, 0x00};
    private static final byte[] SPRINT_NEW = {0x38, (byte)0xff, (byte)0xff, 0x00};

    /** Makes root/dvdroot_ps4/action/script/c0000.hks; null when it is there, else why not (the game's script is
     *  another one: a mod changes it). */
    static String jumpKey(File game, File root) throws IOException {
        File input = gameFile(game, JUMP_SCRIPT), destination = new File(root, JUMP_SCRIPT);
        if (!input.isFile()) { FsUtil.deleteTree(root); return "the action script is missing from the game"; }
        byte[] script = Files.readAllBytes(input.toPath());
        if (!sha256(script).equals(JUMP_INPUT_SHA)) {
            FsUtil.deleteTree(root);
            return "the action script is not the 1.09 file (a mod changes it): jump stays on the dodge button";
        }
        if (destination.isFile() && sha256(Files.readAllBytes(destination.toPath())).equals(JUMP_OUTPUT_SHA)) return null;
        if (script.length < JUMP_SITE + JUMP_OLD.length || script.length < SPRINT_SITE + SPRINT_OLD.length
            || !Arrays.equals(Arrays.copyOfRange(script, JUMP_SITE, JUMP_SITE + JUMP_OLD.length), JUMP_OLD)
            || !Arrays.equals(Arrays.copyOfRange(script, SPRINT_SITE, SPRINT_SITE + SPRINT_OLD.length), SPRINT_OLD))
            throw new FixError("Unexpected action script");
        System.arraycopy(JUMP_NEW, 0, script, JUMP_SITE, JUMP_NEW.length);
        System.arraycopy(SPRINT_NEW, 0, script, SPRINT_SITE, SPRINT_NEW.length);
        if (!sha256(script).equals(JUMP_OUTPUT_SHA)) throw new FixError("The action script does not match the verified result");
        writeFile(destination, script);
        return null;
    }

    // ---- Lamp2Lamp (L2LP delta) ----

    /** One file of an L2LP patch: its game path, the 1.09 and the result's SHA-256, and where its operations are. */
    private static final class Row {
        String name, input, output; long length; int count, operations;
    }
    /** The patch's body, read with bounds checks. */
    private static final class Reader {
        final byte[] body; final ByteBuffer l; int at;
        Reader(byte[] body) { this.body = body; this.l = le(body); }
        int take(long count) throws FixError {
            if (count < 0 || count > body.length - at) throw new FixError("damaged Lamp2Lamp patch file");
            int here = at; at += (int)count; return here;
        }
        long u32() throws FixError { return l.getInt(take(4)) & 0xffffffffL; }
        int u16() throws FixError { return l.getShort(take(2)) & 0xffff; }
        String hex() throws FixError { int p = take(32); return ContentFixes.hex(Arrays.copyOfRange(body, p, p + 32)); }
    }

    /** Applies an L2LP patch to the game's files into `root` (dvdroot_ps4/...); kept while the patch and the files it
     *  changes are the same. */
    static void lamp2lamp(File game, File patch, File root) throws IOException {
        byte[] file = Files.readAllBytes(patch.toPath());
        if (file.length < 8 || !startsWith(file, 0, "L2LP")) throw new FixError("not a Lamp2Lamp patch file: " + patch.getName());
        long size = le(file).getInt(4) & 0xffffffffL;
        if (size > (256L << 20)) throw new FixError("damaged Lamp2Lamp patch file");
        byte[] body = new byte[(int)size];
        Inflater z = new Inflater();
        try {
            z.setInput(file, 8, file.length - 8);
            int made = 0;
            while (!z.finished() && made < body.length) {
                int n = z.inflate(body, made, body.length - made);
                if (n == 0 && (z.needsInput() || z.needsDictionary())) break;
                made += n;
            }
            if (made != body.length || !z.finished()) throw new FixError("damaged Lamp2Lamp patch file");
        } catch (DataFormatException e) {
            throw new FixError("damaged Lamp2Lamp patch file");
        } finally { z.end(); }
        Reader r = new Reader(body);
        long rowCount = r.u32();
        if (rowCount > 100000) throw new FixError("damaged Lamp2Lamp patch file");
        List<Row> rows = new ArrayList<>();
        StringBuilder state = new StringBuilder(VERSION + " " + sha256(file));
        for (long i = 0; i < rowCount; ++i) {
            Row row = new Row();
            int nameLength = r.u16();
            int p = r.take(nameLength);
            row.name = new String(body, p, nameLength, StandardCharsets.UTF_8);
            if (!row.name.startsWith("dvdroot_ps4/") || row.name.contains("..") || row.name.contains("\\"))
                throw new FixError("damaged Lamp2Lamp patch file");
            row.input = r.hex();
            row.output = r.hex();
            row.length = r.u32();
            long count = r.u32();
            if (count > body.length) throw new FixError("damaged Lamp2Lamp patch file");
            row.count = (int)count;
            row.operations = r.at;
            for (int k = 0; k < row.count; ++k) {
                long where = r.u32(), length = r.u32();
                if (where == 0xFFFFFFFFL) r.take(length);
            }
            File source = gameFile(game, row.name);
            if (!source.isFile()) throw new FixError(row.name + " is missing from the game");
            state.append('\n').append(row.name).append(' ').append(stamp(source));
            rows.add(row);
        }
        if (r.at != body.length) throw new FixError("damaged Lamp2Lamp patch file");
        File complete = new File(root, "complete");
        String wanted = sha256(state.toString().getBytes(StandardCharsets.UTF_8));
        if (wanted.equals(readStamp(complete))) return;
        FsUtil.deleteTree(root);
        try {
            for (Row row : rows) {
                byte[] raw = dcxUnpack(Files.readAllBytes(gameFile(game, row.name).toPath()));
                if (!sha256(raw).equals(row.input)) throw new FixError(row.name + " is not the 1.09 file");
                if (row.length > (64L << 20)) throw new FixError("damaged Lamp2Lamp patch file");
                ByteArrayOutputStream result = new ByteArrayOutputStream((int)row.length);
                r.at = row.operations;
                for (int k = 0; k < row.count; ++k) {
                    long where = r.u32(), length = r.u32();
                    if (where == 0xFFFFFFFFL) {
                        int data = r.take(length);
                        result.write(body, data, (int)length);
                    } else {
                        if (where > raw.length || length > raw.length - where) throw new FixError("damaged Lamp2Lamp patch file");
                        result.write(raw, (int)where, (int)length);
                    }
                    if (result.size() > row.length) throw new FixError("damaged Lamp2Lamp patch file");
                }
                byte[] made = result.toByteArray();
                if (!sha256(made).equals(row.output)) throw new FixError(row.name + " does not match the verified result");
                writeFile(new File(root, row.name), dcxPack(made));
            }
            SafeWrite.write(complete, wanted + "\n");
        } catch (IOException | RuntimeException e) {
            FsUtil.deleteTree(root);
            throw e;
        }
    }
}
