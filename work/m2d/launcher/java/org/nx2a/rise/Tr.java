package org.nx2a.rise;

import java.util.Locale;

/** The launcher's two languages, Português and English (Sistema → Idioma / Language; launcher.txt lang=pt|en; the device's language until chosen) */
final class Tr {
    static boolean en = !"pt".equals(Locale.getDefault().getLanguage());
    static String s(String pt, String english) { return en ? english : pt; }
    static Locale num() { return en ? Locale.US : new Locale("pt", "BR"); }   // 6,5 GB / 6.5 GB
}
