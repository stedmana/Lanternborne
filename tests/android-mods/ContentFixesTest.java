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
 *  replacement and that a damaged or wrong input leaves the item off. */
public final class ContentFixesTest {
    static byte[] bytes(int n, int seed) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; ++i) b[i] = (byte)((i * 31 + seed * 7) ^ (i >> 5));
        return b;
    }
    static byte[] le32(long v) { return ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt((int)v).array(); }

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
