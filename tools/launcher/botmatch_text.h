// Bot Match menu text: the names and descriptions of the two full-map missions, built from the player's own
// msg\<lang>\menu_nt.msgbnd.dcx into a RomFS mod for host/mods.c (the tester launcher's text mod, same bytes).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace botmatch {

typedef std::vector<uint8_t> Bytes;

// a DCX file (KRAK or DFLT) -> its contents; false and a reason when it cannot be read
bool un_dcx(const Bytes &dcx, Bytes &out, std::string &why);
// contents -> a DCX with zlib (level 9), laid out like the game's own DFLT files
Bytes dcx_dflt(const Bytes &data);
// the decompressed menu BND4 with the missions' names (FMG 211) and descriptions (FMG 212) for this language;
// 0 = done, 1 = this language has no mission tables (skipped), -1 = error (why)
int patch_menu_bnd(const Bytes &bnd0, const std::string &lang, Bytes &out, std::string &why);

struct Result {
    int written = 0, skipped = 0;
    bool rebuilt = false;
    std::string message;   // one line for the log / window
};
// writes <mod>\romfs\msg\<lang>\menu_nt.msgbnd.dcx for every language of <romfs>\msg that has the tables, through
// <mod>.new, read back and checked; rebuilt only when the source files or the texts changed (botmatch.stamp)
bool install(const std::wstring &romfs, const std::wstring &mod, Result &r);
// removes <mod> (and <mod>.new), only when it holds botmatch.stamp (a folder this code made)
bool remove(const std::wstring &mod, std::string &why);

}  // namespace botmatch
