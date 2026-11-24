// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import java.util.Locale;

/** Log redaction before a report is shared (Lantern Engine lantern_scrub, S4-30). Replaces, in one line of log text:
 *  URLs (ws/wss/http/https) with &lt;server&gt;, the folder after /home/ or /users/ (either slash) with &lt;user&gt;,
 *  "OneDrive - x" with &lt;onedrive&gt;, the value after password= / token= / invite= / secret= with &lt;secret&gt;,
 *  IPv4 and bracketed IPv6 addresses with &lt;address&gt;, save ids (SPRJ + 4 digits) with &lt;save&gt;, and the
 *  values given to {@link #addSecret} with their placeholder. Lantern's "code" and "key" keywords are left out: on
 *  Android they mostly name Vulkan result codes and cache keys, which the report needs. */
final class LogScrub {
    private LogScrub() {}

    private static final String[] URL_SCHEMES={"wss://","ws://","https://","http://"};
    private static final String[] USER_ROOTS={"\\users\\","/users/","/home/"};
    private static final String[] KEYWORDS={"password","token","invite","secret"};
    private static final String ONEDRIVE="onedrive - ";
    private static final String SAVE="sprj";

    private static final int MAX_SECRETS=32;
    private static final String[] secrets=new String[MAX_SECRETS];
    private static final String[] secretMasks=new String[MAX_SECRETS];
    private static int secretCount;

    /** A value always replaced (for example the game folder's own names); ignored under 3 characters. */
    static synchronized void addSecret(String value,String placeholder) {
        if (value==null || value.length()<3 || secretCount>=MAX_SECRETS) return;
        secrets[secretCount]=value.toLowerCase(Locale.ROOT); secretMasks[secretCount]=placeholder; ++secretCount;
    }

    private static boolean digit(char c) { return c>='0' && c<='9'; }
    private static boolean alpha(char c) { return (c>='a' && c<='z') || (c>='A' && c<='Z'); }
    private static boolean hex(char c) { return digit(c) || (c>='a' && c<='f') || (c>='A' && c<='F'); }
    private static boolean endsValue(char c) {
        return c==' ' || c=='\t' || c=='\n' || c=='\r' || c==';' || c==',' || c==')' || c=='"' || c=='\'' || c=='|';
    }
    private static boolean startsFolded(String s,int at,String prefix) { return s.regionMatches(true,at,prefix,0,prefix.length()); }
    private static int skipToSeparator(String s,int at) {
        while (at<s.length()) { char c=s.charAt(at); if (c=='\\' || c=='/' || c=='"' || c==';' || c=='\n' || c=='\r') break; ++at; }
        return at;
    }
    private static int ipv4At(String s,int at) {
        if (at>0) { char b=s.charAt(at-1); if (digit(b) || b=='.' || alpha(b)) return 0; }
        int p=at;
        for (int part=0; part<4; part++) {
            int digits=0;
            while (p<s.length() && digit(s.charAt(p)) && digits<4) { ++p; ++digits; }
            if (digits==0 || digits>3) return 0;
            if (part<3) { if (p>=s.length() || s.charAt(p)!='.') return 0; ++p; }
        }
        if (p<s.length() && (digit(s.charAt(p)) || (s.charAt(p)=='.' && p+1<s.length() && digit(s.charAt(p+1))))) return 0;
        return p-at;
    }
    private static int ipv6At(String s,int at) {
        if (s.charAt(at)!='[') return 0;
        int p=at+1, colons=0;
        while (p<s.length() && (hex(s.charAt(p)) || s.charAt(p)==':' || s.charAt(p)=='.')) { if (s.charAt(p)==':') ++colons; ++p; }
        if (p>=s.length() || s.charAt(p)!=']' || colons<2) return 0;
        return p+1-at;
    }
    private static int saveAt(String s,int at) {
        if (!startsFolded(s,at,SAVE)) return 0;
        int p=at+SAVE.length();
        for (int d=0; d<4; d++,p++) if (p>=s.length() || !digit(s.charAt(p))) return 0;
        return p-at;
    }
    /** The value's start after "keyword =" / "keyword:", or -1. */
    private static int keywordAt(String s,int at) {
        if (at>0 && alpha(s.charAt(at-1))) return -1;
        for (String word:KEYWORDS) {
            if (!startsFolded(s,at,word)) continue;
            int p=at+word.length();
            if (p<s.length() && alpha(s.charAt(p))) continue;
            while (p<s.length() && s.charAt(p)==' ') ++p;
            if (p>=s.length() || (s.charAt(p)!='=' && s.charAt(p)!=':')) continue;
            ++p;
            while (p<s.length() && s.charAt(p)==' ') ++p;
            return p;
        }
        return -1;
    }

    /** The line with the private parts replaced. */
    static String line(String in) {
        if (in==null || in.isEmpty()) return in;
        String[] known; String[] masks; int count;
        synchronized (LogScrub.class) { count=secretCount; known=secrets.clone(); masks=secretMasks.clone(); }
        StringBuilder out=new StringBuilder(in.length());
        int i=0;
        outer:
        while (i<in.length()) {
            int best=0; String mask=null;
            for (int k=0; k<count; k++) if (known[k].length()>best && startsFolded(in,i,known[k])) { best=known[k].length(); mask=masks[k]; }
            if (best>0) { out.append(mask); i+=best; continue; }
            for (String scheme:URL_SCHEMES) {
                if (!startsFolded(in,i,scheme)) continue;
                int p=i+scheme.length();
                while (p<in.length() && !endsValue(in.charAt(p))) ++p;
                out.append("<server>"); i=p; continue outer;
            }
            for (String root:USER_ROOTS) {
                if (!startsFolded(in,i,root)) continue;
                out.append(in,i,i+root.length()).append("<user>");
                i=skipToSeparator(in,i+root.length()); continue outer;
            }
            if (startsFolded(in,i,ONEDRIVE)) { out.append("<onedrive>"); i=skipToSeparator(in,i+ONEDRIVE.length()); continue; }
            int value=keywordAt(in,i);
            if (value>=0) {
                out.append(in,i,value);
                int p=value;
                while (p<in.length() && !endsValue(in.charAt(p))) ++p;
                if (p>value) out.append("<secret>");
                i=p; continue;
            }
            int n=ipv4At(in,i);
            if (n==0) n=ipv6At(in,i);
            if (n>0) { out.append("<address>"); i+=n; continue; }
            n=saveAt(in,i);
            if (n>0) { out.append("<save>"); i+=n; continue; }
            out.append(in.charAt(i)); ++i;
        }
        return out.toString();
    }
}
