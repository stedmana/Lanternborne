// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import static com.ducvd89.bloodborne.T.*;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.zip.Deflater;

/** Host-JDK tests of ContentFixes with made-up files (the real ones are the game's): the DCX container, the BND4
 *  replacement and the Lamp2Lamp (L2LP) delta, and that a damaged or wrong input leaves the item off. */
public final class ContentFixesTest {
    static byte[] bytes(int n, int seed) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; ++i) b[i] = (byte)((i * 31 + seed * 7) ^ (i >> 5));
        return b;
    }
    static byte[] le32(long v) { return ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt((int)v).array(); }

    /** An L2LP patch of one file: copies and an insert, as tools/make_lamp2lamp.py writes them. */
    static byte[] l2lp(String name, byte[] base, byte[] target, List<long[]> copies, byte[] inserted) throws Exception {
        ByteArrayOutputStream body = new ByteArrayOutputStream();
        body.write(le32(1));
        byte[] n = name.getBytes(StandardCharsets.UTF_8);
        body.write(new byte[]{(byte)n.length, 0}); body.write(n);
        body.write(ContentFixes.digest().digest(base)); body.write(ContentFixes.digest().digest(target));
        body.write(le32(target.length)); body.write(le32(copies.size() + 1));
        for (long[] c : copies) { body.write(le32(c[0])); body.write(le32(c[1])); }
        body.write(le32(0xFFFFFFFFL)); body.write(le32(inserted.length)); body.write(inserted);
        byte[] raw = body.toByteArray();
        Deflater d = new Deflater(9); d.setInput(raw); d.finish();
        byte[] buf = new byte[raw.length + 1024]; int size = d.deflate(buf); d.end();
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write("L2LP".getBytes(StandardCharsets.US_ASCII)); out.write(le32(raw.length)); out.write(buf, 0, size);
        return out.toByteArray();
    }

    public static void main(String[] args) throws Exception {
        test("dcx round trip", () -> {
            byte[] raw = bytes(300000, 1);
            byte[] packed = ContentFixes.dcxPack(raw);
            eq("DCX", new String(packed, 0, 3, StandardCharsets.US_ASCII));
            yes(Arrays.equals(raw, ContentFixes.dcxUnpack(packed)));
            byte[] plain = bytes(10, 2);
            yes(plain == ContentFixes.dcxUnpack(plain), "not DCX: as it is");
        });
        test("dcx damaged", () -> {
            byte[] packed = ContentFixes.dcxPack(bytes(5000, 3));
            byte[] cut = Arrays.copyOf(packed, packed.length - 20);
            try { ContentFixes.dcxUnpack(cut); yes(false, "no error"); } catch (ContentFixes.FixError expected) {}
        });
        test("binder replace", () -> {
            // BND4: header 0x40, one entry of 0x24, a UTF-16 name, the file's data.
            byte[] data = bytes(100, 4);
            String name = "N:\\x\\sfx\\" + ContentFixes.EFFECT_NAME;
            int nameAt = 0x40 + 0x24, dataAt = nameAt + 2 * name.length() + 2;
            byte[] b = new byte[dataAt + data.length];
            ByteBuffer l = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
            System.arraycopy("BND4".getBytes(StandardCharsets.US_ASCII), 0, b, 0, 4);
            l.putInt(0x0c, 1); l.putLong(0x20, 0x24); b[0x30] = 1; b[0x31] = 0x74;
            l.putLong(0x48, data.length); l.putLong(0x50, data.length); l.putInt(0x58, dataAt); l.putInt(0x60, nameAt);
            for (int i = 0; i < name.length(); ++i) b[nameAt + 2 * i] = (byte)name.charAt(i);
            System.arraycopy(data, 0, b, dataAt, data.length);
            yes(Arrays.equals(data, ContentFixes.binderFile(b, ContentFixes.EFFECT_NAME)));
            byte[] other = bytes(77, 5);
            byte[] out = ContentFixes.replaceBinderFile(b, ContentFixes.EFFECT_NAME, other);
            yes(Arrays.equals(other, ContentFixes.binderFile(out, ContentFixes.EFFECT_NAME)));
            eq(0, (out.length - other.length) % 16);
        });
        test("lamp2lamp patch applies and is kept", () -> {
            File root = temp(), game = new File(root, "game"), cache = new File(root, "cache");
            String rel = "dvdroot_ps4/map/mapstudio/m00_00_00_00.msb.dcx";
            byte[] base = bytes(4000, 6);
            write(new File(game, rel), ContentFixes.dcxPack(base));
            byte[] inserted = "lamp".getBytes(StandardCharsets.US_ASCII);
            ByteArrayOutputStream t = new ByteArrayOutputStream();
            t.write(base, 0, 1000); t.write(base, 2000, 500); t.write(inserted);
            byte[] target = t.toByteArray();
            List<long[]> copies = new ArrayList<>();
            copies.add(new long[]{0, 1000}); copies.add(new long[]{2000, 500});
            File patch = new File(root, "mods/" + ContentFixes.LAMP2LAMP);
            write(patch, l2lp(rel, base, target, copies, inserted));
            ContentFixes.Options o = new ContentFixes.Options();
            o.effectFix = false; o.lamp2lamp = 1; o.patchFolders.add(new File(root, "mods"));
            List<String> log = new ArrayList<>();
            ContentFixes.Result r = ContentFixes.prepare(game, cache, o, log::add);
            eq(1, r.layers.size(), log.toString());
            eq(list("patch.lamp2lamp"), r.rulesetTokens);
            File made = new File(cache, "lamp2lamp/" + rel);
            yes(Arrays.equals(target, ContentFixes.dcxUnpack(read(made))));
            long time = made.lastModified();
            Thread.sleep(20);
            r = ContentFixes.prepare(game, cache, o, log::add);
            eq(1, r.layers.size());
            eq(time, made.lastModified(), "kept, not made again");
            // The overlay takes the layer like a mod.
            ModLoader.Layout layout = ModLoader.contentRoot(new File(cache, "lamp2lamp"));
            yes(layout != null);
            if (File.separatorChar == '/') eq(1, ModLoader.modFiles(new File(cache, "lamp2lamp")).size()); // posix paths
            // Another game file: off, and nothing applied.
            write(new File(game, rel), ContentFixes.dcxPack(bytes(4000, 9)));
            log.clear();
            r = ContentFixes.prepare(game, cache, o, log::add);
            eq(0, r.layers.size());
            eq(0, r.rulesetTokens.size());
            contains(log.toString(), "is not the 1.09 file");
            no(new File(cache, "lamp2lamp").exists());
        });
        test("lamp2lamp missing patch", () -> {
            File root = temp();
            ContentFixes.Options o = new ContentFixes.Options();
            o.effectFix = false; o.lamp2lamp = 2; o.patchFolders.add(new File(root, "mods"));
            List<String> log = new ArrayList<>();
            ContentFixes.Result r = ContentFixes.prepare(new File(root, "game"), new File(root, "cache"), o, log::add);
            eq(0, r.layers.size());
            contains(log.toString(), "lamp2lamp.bin is missing");
        });
        test("effect fix and jump key leave other files alone", () -> {
            File root = temp(), game = new File(root, "game"), cache = new File(root, "cache");
            write(new File(game, ContentFixes.EFFECT_FIXES[0][0]), ContentFixes.dcxPack(bytes(500, 1)));
            write(new File(game, ContentFixes.JUMP_SCRIPT), bytes(500, 2));
            ContentFixes.Options o = new ContentFixes.Options();
            o.effectFix = true; o.jumpButton = true;
            List<String> log = new ArrayList<>();
            ContentFixes.Result r = ContentFixes.prepare(game, cache, o, log::add);
            eq(0, r.layers.size(), log.toString());
            contains(log.toString(), "is not the 1.09 file");
        });
        System.exit(finish());
    }
}
