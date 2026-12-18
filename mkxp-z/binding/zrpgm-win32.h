/*
** zrpgm-win32.h
**
** Windows API layer for RGSS games running outside Windows.
**
** This file is part of mkxp.
**
** mkxp is free software: you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation, either version 2 of the License, or
** (at your option) any later version.
**
** mkxp is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef ZRPGM_WIN32_H
#define ZRPGM_WIN32_H

#include <string>
#include <vector>

#include "miniffi.h"

/* How a Win32API.new(dll, func) request is served. */
enum ZrpgmWin32Kind {
	/* Implemented by this layer. */
	ZW32_IMPLEMENTED = 0,
	/* A DLL that ships with Windows, function not implemented:
	 * served by a stub that returns 0, and reported. */
	ZW32_SYSTEM_STUB,
	/* A DLL that does not ship with Windows (it came with the game) and
	 * that this layer does not know: the caller may still look for a
	 * native replacement (lib<name>.so) before falling back to the stub. */
	ZW32_FOREIGN_STUB
};

struct ZrpgmWin32Resolution {
	MINIFFI_FUNC fn;
	ZrpgmWin32Kind kind;
	/* DLL name without directory or extension, lower case. */
	std::string dll;
};

/* Never fails: there is always something callable in 'out.fn'. */
void zrpgmWin32Resolve(const char *dll, const char *func,
                       ZrpgmWin32Resolution &out);

/* Records a function the game asked for and nobody implements
 * ("dll!func"), once per run, in the log and in zrpgm_win32_missing.txt. */
void zrpgmWin32ReportMissing(const std::string &dll, const std::string &func);

/* The code page behind CP_ACP. When nobody sets it, it is guessed from the
 * game's INI and the device language. */
void zrpgmWin32SetAnsiCodepage(unsigned codepage);

/* Defines the ZRPGM Ruby module and evaluates the embedded prelude. */
void zrpgmWin32BindingInit();

#endif // ZRPGM_WIN32_H
