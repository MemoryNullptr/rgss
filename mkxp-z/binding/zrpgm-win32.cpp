/*
** zrpgm-win32.cpp
**
** Windows API layer for RGSS games running outside Windows.
**
** RGSS scripts reach Windows through Win32API.new(dll, func, in, out).
** Outside Windows there is nothing behind those names, so this file gives
** the most used ones a real implementation with the semantics a 32-bit
** Windows program expects: INI files, code page conversion, keyboard and
** mouse state, the game window, memory blocks, files, the clipboard, and
** the DLLs some script libraries ship with the game (wfcrypt).
**
** Conventions kept from Windows so scripts need no change:
**  - integers are 32 bits, results are sign-extended like Ruby's own
**    Win32API did;
**  - pointers handed to scripts as numbers come from a memory block that
**    lives below 2 GB, so they survive a round trip through pack('l');
**  - paths shown to scripts look like "Z:\dir\file" (Z: is the device's
**    root), and every function that takes a path accepts both that form
**    and the native one, ignoring case like Windows does.
**
** Functions run without the Ruby lock held (see miniffi-binding.cpp), so
** nothing here may touch Ruby objects. The ZRPGM module at the end is the
** only part that talks to Ruby.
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

#include "zrpgm-win32.h"

#include <SDL.h>
#include <iconv.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <dirent.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef ZRPGM_WIN32_STANDALONE
#ifdef __ANDROID__
#include "util/android-jni.h"
#endif
#include "binding-util.h"
#include "config.h"
#include "debugwriter.h"
#include "eventthread.h"
#include "filesystem.h"
#include "font.h"
#include "graphics.h"
#include "input.h"
#include "sharedstate.h"

#include <physfs.h>
#endif

#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"

typedef mffi_value V;

#define ZW_ARGS                                                               \
	V a0, V a1, V a2, V a3, V a4, V a5, V a6, V a7, V a8, V a9, V a10, V a11, \
	    V a12, V a13, V a14, V a15
#define ZW_FN(name) static V name(ZW_ARGS)

/* ------------------------------------------------------------------------
 * Argument and result helpers
 * ---------------------------------------------------------------------- */

/* A pointer that made a round trip through a signed 32-bit Ruby Integer
 * comes back sign-extended. No user-space address looks like that. */
static inline uintptr_t fixAddr(V v) {
	if ((uint64_t)v >> 32 == 0xFFFFFFFFull)
		return (uintptr_t)((uint64_t)v & 0xFFFFFFFFull);
	return (uintptr_t)v;
}

template <typename T> static inline T *P(V v) { return (T *)fixAddr(v); }
static inline int32_t I(V v) { return (int32_t)(uint32_t)v; }
static inline uint32_t U(V v) { return (uint32_t)v; }
/* Result as a signed 32-bit value (what Ruby's Win32API returned). */
static inline V R(int64_t x) { return (V)(int64_t)(int32_t)x; }

static inline void put16(void *p, size_t off, uint16_t v) {
	memcpy((char *)p + off, &v, 2);
}
static inline void put32(void *p, size_t off, uint32_t v) {
	memcpy((char *)p + off, &v, 4);
}
static inline uint32_t get32(const void *p, size_t off) {
	uint32_t v;
	memcpy(&v, (const char *)p + off, 4);
	return v;
}

enum {
	ERR_SUCCESS = 0,
	ERR_FILE_NOT_FOUND = 2,
	ERR_PATH_NOT_FOUND = 3,
	ERR_ACCESS_DENIED = 5,
	ERR_INVALID_HANDLE = 6,
	ERR_NOT_ENOUGH_MEMORY = 8,
	ERR_NO_MORE_FILES = 18,
	ERR_FILE_EXISTS = 80,
	ERR_INVALID_PARAMETER = 87,
	ERR_INSUFFICIENT_BUFFER = 122,
	ERR_ALREADY_EXISTS = 183,
	ERR_NO_UNICODE_TRANSLATION = 1113
};

static uint32_t lastError = 0;

/* The fake handles scripts get. They only need to be stable and non-zero. */
enum {
	HWND_GAME = 0x00010ACE,
	HWND_DESKTOP = 0x00010010,
	HDC_GAME = 0x00015001,
	HMENU_GAME = 0x00017001,
	HEAP_PROCESS = 0x00018001,
	HANDLE_PSEUDO = 0x00019001
};

static void logLine(const std::string &line) {
#ifndef ZRPGM_WIN32_STANDALONE
	Debug() << line;
#else
	fprintf(stderr, "%s\n", line.c_str());
#endif
}

/* After anything that reaches Java on Android (message box, clipboard, links,
 * locale): the call can fail there and leave an exception pending. */
static void javaCallDone(const char *what) {
#if defined(__ANDROID__) && !defined(ZRPGM_WIN32_STANDALONE)
	AndroidJni::dropPendingException(what);
#else
	(void)what;
#endif
}

static void gameSize(int &w, int &h) {
	w = 640;
	h = 480;
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState) {
		w = shState->graphics().width();
		h = shState->graphics().height();
	}
#endif
}

/* ------------------------------------------------------------------------
 * Low memory block
 *
 * Scripts keep addresses in 32-bit integers ("l" in pack and in the
 * Win32API signature). Everything this layer hands out as an address
 * comes from one mapping placed below 2 GB.
 * ---------------------------------------------------------------------- */

namespace lowmem {

static uint8_t *base = 0;
static size_t capacity = 0;
static size_t used = 0;
static bool failed = false;
/* Free blocks by size class (the class is the block size, a power of 2). */
static std::map<uint32_t, std::vector<uint8_t *> > freeBlocks;

struct Header {
	uint32_t blockSize; /* size class, header included */
	uint32_t userSize;  /* what the caller asked for */
	uint32_t magic;
	uint32_t pad;
};

static const uint32_t MAGIC = 0x5A57334Du;

static void init() {
	if (base || failed)
		return;
	const size_t want = 64u << 20;
	static const uintptr_t hints[] = {0x20000000u, 0x30000000u, 0x40000000u,
	                                  0x10000000u, 0x50000000u, 0x60000000u};
	for (size_t i = 0; i < sizeof(hints) / sizeof(hints[0]); i++) {
		void *p = mmap((void *)hints[i], want, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p == MAP_FAILED)
			continue;
		if ((uintptr_t)p + want <= 0x7FFF0000u) {
			base = (uint8_t *)p;
			capacity = want;
			return;
		}
		munmap(p, want);
	}
#ifdef MAP_32BIT
	void *p = mmap(0, want, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_32BIT, -1,
	               0);
	if (p != MAP_FAILED && (uintptr_t)p + want <= 0x7FFF0000u) {
		base = (uint8_t *)p;
		capacity = want;
		return;
	}
	if (p != MAP_FAILED)
		munmap(p, want);
#endif
	failed = true;
	logLine("[win32] no address space below 2 GB: memory functions return 0");
}

static void *alloc(size_t size) {
	init();
	if (!base)
		return 0;
	uint32_t block = 32;
	while (block < size + sizeof(Header)) {
		if (block >= (1u << 30))
			return 0;
		block <<= 1;
	}
	uint8_t *p = 0;
	std::vector<uint8_t *> &list = freeBlocks[block];
	if (!list.empty()) {
		p = list.back();
		list.pop_back();
	} else {
		if (used + block > capacity)
			return 0;
		p = base + used;
		used += block;
	}
	Header *h = (Header *)p;
	h->blockSize = block;
	h->userSize = (uint32_t)size;
	h->magic = MAGIC;
	h->pad = 0;
	memset(p + sizeof(Header), 0, block - sizeof(Header));
	return p + sizeof(Header);
}

static Header *headerOf(void *user) {
	if (!base || !user)
		return 0;
	uint8_t *p = (uint8_t *)user - sizeof(Header);
	if (p < base || p >= base + used)
		return 0;
	Header *h = (Header *)p;
	return h->magic == MAGIC ? h : 0;
}

static bool release(void *user) {
	Header *h = headerOf(user);
	if (!h)
		return false;
	h->magic = 0;
	freeBlocks[h->blockSize].push_back((uint8_t *)h);
	return true;
}

static size_t sizeOf(void *user) {
	Header *h = headerOf(user);
	return h ? h->userSize : 0;
}

static char *dupBytes(const char *data, size_t len) {
	char *p = (char *)alloc(len + 2);
	if (p)
		memcpy(p, data, len);
	return p;
}

} // namespace lowmem

/* ------------------------------------------------------------------------
 * Text: code pages, UTF-8, UTF-16
 * ---------------------------------------------------------------------- */

static bool isValidUtf8(const char *s, size_t n) {
	const unsigned char *p = (const unsigned char *)s;
	size_t i = 0;
	while (i < n) {
		unsigned char c = p[i];
		size_t need;
		if (c < 0x80) {
			i++;
			continue;
		} else if (c >= 0xC2 && c <= 0xDF)
			need = 1;
		else if (c >= 0xE0 && c <= 0xEF)
			need = 2;
		else if (c >= 0xF0 && c <= 0xF4)
			need = 3;
		else
			return false;
		/* the continuation bytes are at i+1 .. i+need */
		if (i + need >= n)
			return false;
		for (size_t k = 1; k <= need; k++)
			if ((p[i + k] & 0xC0) != 0x80)
				return false;
		i += need + 1;
	}
	return true;
}

static bool isAscii(const char *s, size_t n) {
	for (size_t i = 0; i < n; i++)
		if ((unsigned char)s[i] >= 0x80)
			return false;
	return true;
}

/* The code page behind CP_ACP. 0 = not decided yet. */
static unsigned configuredAcp = 0;

static unsigned detectAcp() {
	/* The game's own INI is the best witness: a title written in the
	 * maker's code page is not valid UTF-8. */
	std::string data;
	FILE *f = fopen("Game.ini", "rb");
	if (f) {
		char buf[4096];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
			data.append(buf, n);
		fclose(f);
	}
	if (!data.empty() && !isAscii(data.data(), data.size()) &&
	    !isValidUtf8(data.data(), data.size())) {
		iconv_t cd = iconv_open("UTF-8", "CP932");
		if (cd != (iconv_t)-1) {
			std::string out(data.size() * 4 + 16, '\0');
			char *ip = (char *)data.data();
			size_t il = data.size();
			char *op = &out[0];
			size_t ol = out.size();
			size_t r = iconv(cd, &ip, &il, &op, &ol);
			iconv_close(cd);
			if (r != (size_t)-1)
				return 932;
		}
		return 1252;
	}
	const char *lang = getenv("ZRPGM_LOCALE");
	std::string l = lang ? lang : "";
#ifndef ZRPGM_WIN32_STANDALONE
	if (l.empty()) {
		SDL_Locale *locales = SDL_GetPreferredLocales();
		javaCallDone("locale");
		if (locales) {
			if (locales[0].language)
				l = locales[0].language;
			SDL_free(locales);
		}
	}
#endif
	if (l.compare(0, 2, "ja") == 0)
		return 932;
	if (l.compare(0, 2, "zh") == 0)
		return 936;
	if (l.compare(0, 2, "ko") == 0)
		return 949;
	if (l.compare(0, 2, "ru") == 0)
		return 1251;
	return 1252;
}

static unsigned ansiCodepage() {
	if (!configuredAcp)
		configuredAcp = detectAcp();
	return configuredAcp;
}

void zrpgmWin32SetAnsiCodepage(unsigned codepage) { configuredAcp = codepage; }

/* iconv name of a Windows code page number. */
static std::string codepageName(unsigned cp) {
	switch (cp) {
	case 0:  /* CP_ACP */
	case 1:  /* CP_OEMCP */
	case 2:  /* CP_MACCP */
	case 3:  /* CP_THREAD_ACP */
		return codepageName(ansiCodepage());
	case 65001:
		return "UTF-8";
	case 65000:
		return "UTF-7";
	case 1200:
		return "UTF-16LE";
	case 1201:
		return "UTF-16BE";
	case 20127:
		return "ASCII";
	case 28591:
		return "ISO-8859-1";
	case 28592:
		return "ISO-8859-2";
	case 28605:
		return "ISO-8859-15";
	case 20932:
	case 51932:
		return "EUC-JP";
	case 50220:
	case 50221:
	case 50222:
		return "ISO-2022-JP";
	case 51949:
		return "EUC-KR";
	case 54936:
		return "GB18030";
	case 20866:
		return "KOI8-R";
	default: {
		char buf[32];
		snprintf(buf, sizeof(buf), "CP%u", cp);
		return buf;
	}
	}
}

/* Converts between charsets. What cannot be converted becomes '?', as
 * Windows does; 'lossy' tells whether that happened. */
static std::string iconvert(const char *to, const char *from, const char *in,
                            size_t inLen, bool *lossy = 0) {
	if (lossy)
		*lossy = false;
	iconv_t cd = iconv_open(to, from);
	if (cd == (iconv_t)-1) {
		if (lossy)
			*lossy = true;
		return std::string(in, inLen);
	}
	const bool fromWide = !strncmp(from, "UTF-16", 6);
	const bool fromUtf8 = !strcmp(from, "UTF-8");
	const bool toWide = !strncmp(to, "UTF-16", 6);
	const bool toWideBE = !strcmp(to, "UTF-16BE");

	std::string out;
	char buf[2048];
	char *ip = (char *)in;
	size_t il = inLen;
	for (;;) {
		char *op = buf;
		size_t ol = sizeof(buf);
		size_t r = iconv(cd, &ip, &il, &op, &ol);
		int e = errno;
		out.append(buf, sizeof(buf) - ol);
		if (r != (size_t)-1)
			break;
		if (e == E2BIG)
			continue;
		if (e != EILSEQ && e != EINVAL)
			break;
		/* Drop one character of input, put '?' in its place. */
		if (lossy)
			*lossy = true;
		size_t unit = 1;
		if (fromWide) {
			unit = 2;
			if (il >= 4) {
				unsigned hi = (unsigned char)ip[1];
				if (hi >= 0xD8 && hi <= 0xDB)
					unit = 4;
			}
		} else if (fromUtf8) {
			unsigned char c = (unsigned char)ip[0];
			if (c >= 0xF0)
				unit = 4;
			else if (c >= 0xE0)
				unit = 3;
			else if (c >= 0xC0)
				unit = 2;
			while (unit > 1 && (unit > il || ((unsigned char)ip[unit - 1] & 0xC0) != 0x80))
				unit--;
		}
		if (unit > il)
			unit = il;
		if (unit == 0)
			break;
		ip += unit;
		il -= unit;
		if (toWide) {
			if (toWideBE)
				out.append("\0?", 2);
			else
				out.append("?\0", 2);
		} else {
			out.push_back('?');
		}
		if (il == 0)
			break;
	}
	iconv_close(cd);
	return out;
}

static size_t wideLen(const uint16_t *w) {
	size_t n = 0;
	if (!w)
		return 0;
	for (;;) {
		uint16_t c;
		memcpy(&c, (const char *)w + n * 2, 2);
		if (!c)
			break;
		n++;
	}
	return n;
}

static std::string wideToUtf8(const uint16_t *w, size_t units) {
	if (!w || !units)
		return std::string();
	return iconvert("UTF-8", "UTF-16LE", (const char *)w, units * 2);
}

static std::string utf8ToWide(const std::string &s) {
	return iconvert("UTF-16LE", "UTF-8", s.data(), s.size());
}

/* Text that reached an "A" function. On Windows it must be in the ANSI code
 * page; many scripts pass RGSS's UTF-8 strings as they are. Text that is
 * valid UTF-8 is taken as UTF-8, anything else as ANSI. */
static std::string ansiToUtf8(const char *s, size_t n) {
	if (!s || !n)
		return std::string();
	if (isValidUtf8(s, n))
		return std::string(s, n);
	return iconvert("UTF-8", codepageName(0).c_str(), s, n);
}

static std::string ansiToUtf8(const char *s) {
	return s ? ansiToUtf8(s, strlen(s)) : std::string();
}

static std::string utf8ToAnsi(const std::string &s) {
	if (isAscii(s.data(), s.size()))
		return s;
	return iconvert(codepageName(0).c_str(), "UTF-8", s.data(), s.size());
}

static void copyAnsi(char *dst, size_t size, const std::string &s) {
	if (!dst || !size)
		return;
	size_t n = std::min(s.size(), size - 1);
	memcpy(dst, s.data(), n);
	dst[n] = 0;
}

/* ------------------------------------------------------------------------
 * Paths
 * ---------------------------------------------------------------------- */

/* "Z:\dir\file", ".\file", "dir\file" -> native. */
static std::string localPath(const std::string &utf8) {
	std::string p = utf8;
	std::replace(p.begin(), p.end(), '\\', '/');
	if (p.size() >= 2 && isalpha((unsigned char)p[0]) && p[1] == ':') {
		p.erase(0, 2);
		if (p.empty() || p[0] != '/')
			p.insert(0, "/");
	}
	while (p.size() >= 2 && p[0] == '.' && p[1] == '/')
		p.erase(0, 2);
	/* trailing blanks and dots mean nothing to Windows */
	while (p.size() > 1 && (p[p.size() - 1] == ' '))
		p.erase(p.size() - 1);
	return p;
}

/* Finds the path on disk the way Windows would: ignoring letter case.
 * A path that does not exist comes back unchanged past the last part that
 * was found, so it can be created. */
static std::string resolveCase(const std::string &path) {
	struct stat st;
	if (path.empty() || stat(path.c_str(), &st) == 0)
		return path;

	std::string cur = path[0] == '/' ? "" : ".";
	bool searching = true;
	size_t pos = 0;
	while (pos <= path.size()) {
		size_t next = path.find('/', pos);
		if (next == std::string::npos)
			next = path.size();
		std::string part = path.substr(pos, next - pos);
		pos = next + 1;
		if (part.empty() || part == ".")
			continue;
		std::string candidate = cur + "/" + part;
		if (searching && stat(candidate.c_str(), &st) != 0) {
			bool found = false;
			DIR *d = opendir(cur.empty() ? "/" : cur.c_str());
			if (d) {
				struct dirent *e;
				while ((e = readdir(d))) {
					if (!strcasecmp(e->d_name, part.c_str())) {
						candidate = cur + "/" + e->d_name;
						found = true;
						break;
					}
				}
				closedir(d);
			}
			if (!found)
				searching = false;
		}
		cur = candidate;
	}
	if (cur.compare(0, 2, "./") == 0)
		cur.erase(0, 2);
	return cur;
}

static std::string pathFromAnsi(const char *p) {
	return resolveCase(localPath(ansiToUtf8(p)));
}

static std::string pathFromWide(const uint16_t *p) {
	return resolveCase(localPath(wideToUtf8(p, wideLen(p))));
}

static std::string currentDir() {
	char buf[4096];
	if (!getcwd(buf, sizeof(buf)))
		return ".";
	return buf;
}

/* Native path -> the form shown to scripts. */
static std::string winPath(const std::string &native) {
	std::string p = native;
	if (p.empty() || p[0] != '/')
		p = currentDir() + "/" + p;
	std::replace(p.begin(), p.end(), '/', '\\');
	return "Z:" + p;
}

/* Where the game may write things that Windows would keep in the user's
 * profile (AppData, Documents). */
static std::string userDataDir() {
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState && !shState->config().customDataPath.empty()) {
		std::string p = shState->config().customDataPath;
		while (p.size() > 1 && p[p.size() - 1] == '/')
			p.erase(p.size() - 1);
		return p;
	}
#endif
	return currentDir();
}

static std::string exeName() {
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState && !shState->config().execName.empty())
		return shState->config().execName + ".exe";
#endif
	return "Game.exe";
}

static bool readWholeFile(const std::string &path, std::string &out) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return false;
	char buf[8192];
	size_t n;
	out.clear();
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		out.append(buf, n);
	fclose(f);
	return true;
}

static bool writeWholeFile(const std::string &path, const std::string &data) {
	FILE *f = fopen(path.c_str(), "wb");
	if (!f)
		return false;
	bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
	fclose(f);
	return ok;
}

/* ------------------------------------------------------------------------
 * INI files (GetPrivateProfile*)
 * ---------------------------------------------------------------------- */

namespace ini {

static std::string trim(const std::string &s) {
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t'))
		a++;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r'))
		b--;
	return s.substr(a, b - a);
}

static bool same(const std::string &a, const std::string &b) {
	return a.size() == b.size() && !strncasecmp(a.data(), b.data(), a.size());
}

struct Line {
	enum Kind { Other, Section, Key } kind;
	std::string raw;
	std::string name;  /* section or key */
	std::string value; /* key only */
};

static std::vector<Line> parse(const std::string &data) {
	std::vector<Line> lines;
	size_t pos = 0;
	/* UTF-8 byte order mark */
	if (data.size() >= 3 && !memcmp(data.data(), "\xEF\xBB\xBF", 3))
		pos = 3;
	while (pos < data.size()) {
		size_t end = data.find('\n', pos);
		if (end == std::string::npos)
			end = data.size();
		Line l;
		l.kind = Line::Other;
		l.raw = data.substr(pos, end - pos);
		if (!l.raw.empty() && l.raw[l.raw.size() - 1] == '\r')
			l.raw.erase(l.raw.size() - 1);
		std::string t = trim(l.raw);
		if (!t.empty() && t[0] == '[') {
			size_t close = t.find(']');
			if (close != std::string::npos) {
				l.kind = Line::Section;
				l.name = trim(t.substr(1, close - 1));
			}
		} else if (!t.empty() && t[0] != ';') {
			size_t eq = t.find('=');
			if (eq != std::string::npos && eq > 0) {
				l.kind = Line::Key;
				l.name = trim(t.substr(0, eq));
				l.value = trim(t.substr(eq + 1));
				size_t n = l.value.size();
				if (n >= 2 && (l.value[0] == '"' || l.value[0] == '\'') &&
				    l.value[n - 1] == l.value[0])
					l.value = l.value.substr(1, n - 2);
			}
		}
		lines.push_back(l);
		pos = end + 1;
	}
	return lines;
}

/* The file as bytes in the encoding the caller works in: an INI saved as
 * UTF-16 is brought to that encoding first. */
static bool load(const std::string &path, const char *encoding,
                 std::string &data) {
	if (!readWholeFile(path, data))
		return false;
	if (data.size() >= 2 && (unsigned char)data[0] == 0xFF &&
	    (unsigned char)data[1] == 0xFE)
		data = iconvert(encoding, "UTF-16LE", data.data() + 2, data.size() - 2);
	return true;
}

/* Returns false when the default applies. With 'key' null the result is
 * the list of keys, with 'section' null the list of sections, each one
 * followed by a NUL. */
static bool query(const std::string &data, const std::string *section,
                  const std::string *key, std::string &result, bool &isList) {
	std::vector<Line> lines = parse(data);
	result.clear();
	isList = !section || !key;
	bool inSection = false;
	for (size_t i = 0; i < lines.size(); i++) {
		const Line &l = lines[i];
		if (l.kind == Line::Section) {
			if (!section) {
				result += l.name;
				result.push_back('\0');
			}
			inSection = section && same(l.name, *section);
		} else if (l.kind == Line::Key && inSection) {
			if (!key) {
				result += l.name;
				result.push_back('\0');
			} else if (same(l.name, *key)) {
				result = l.value;
				return true;
			}
		}
	}
	return isList;
}

static bool write(const std::string &path, const std::string *section,
                  const std::string *key, const std::string *value) {
	if (!section)
		return false;
	std::string data;
	readWholeFile(path, data);
	std::vector<Line> lines = parse(data);
	std::vector<Line> out;
	bool inSection = false, sectionSeen = false, done = false;
	for (size_t i = 0; i < lines.size(); i++) {
		const Line &l = lines[i];
		if (l.kind == Line::Section) {
			if (inSection && !done && key && value) {
				/* leaving the section without having found the key */
				Line n;
				n.kind = Line::Key;
				n.raw = *key + "=" + *value;
				size_t at = out.size();
				while (at > 0 && ini::trim(out[at - 1].raw).empty())
					at--;
				out.insert(out.begin() + at, n);
				done = true;
			}
			inSection = same(l.name, *section);
			if (inSection) {
				sectionSeen = true;
				if (!key)
					continue; /* delete the whole section */
			}
		} else if (inSection) {
			if (!key)
				continue;
			if (l.kind == Line::Key && same(l.name, *key)) {
				if (value && !done) {
					Line n = l;
					n.raw = l.name + "=" + *value;
					out.push_back(n);
				}
				done = true;
				continue;
			}
		}
		out.push_back(l);
	}
	if (key && value && !done) {
		if (!sectionSeen) {
			Line s;
			s.kind = Line::Section;
			s.raw = "[" + *section + "]";
			out.push_back(s);
		}
		Line n;
		n.kind = Line::Key;
		n.raw = *key + "=" + *value;
		out.push_back(n);
	}
	std::string text;
	for (size_t i = 0; i < out.size(); i++) {
		text += out[i].raw;
		text += "\r\n";
	}
	return writeWholeFile(path, text);
}

} // namespace ini

ZW_FN(k32_GetPrivateProfileStringA) {
	const char *app = P<char>(a0), *key = P<char>(a1), *def = P<char>(a2);
	char *ret = P<char>(a3);
	uint32_t size = U(a4);
	const char *file = P<char>(a5);
	if (!ret || size == 0)
		return 0;

	std::string result, data, sApp = app ? app : "", sKey = key ? key : "";
	bool isList = !app || !key;
	bool found = false;
	if (file && ini::load(pathFromAnsi(file), codepageName(0).c_str(), data))
		found = ini::query(data, app ? &sApp : 0, key ? &sKey : 0, result, isList);
	if (!found && !isList)
		result = ini::trim(def ? def : "");

	if (isList) {
		if (size < 2) {
			ret[0] = 0;
			return 0;
		}
		size_t n = result.size();
		if (n + 1 > size) {
			n = size - 2;
			memcpy(ret, result.data(), n);
			ret[n] = 0;
			ret[n + 1] = 0;
			return R(n);
		}
		memcpy(ret, result.data(), n);
		ret[n] = 0;
		return R(n ? n - 1 : 0);
	}
	size_t n = std::min<size_t>(result.size(), size - 1);
	memcpy(ret, result.data(), n);
	ret[n] = 0;
	return R(n);
}

ZW_FN(k32_GetPrivateProfileStringW) {
	const uint16_t *app = P<uint16_t>(a0), *key = P<uint16_t>(a1),
	               *def = P<uint16_t>(a2);
	uint16_t *ret = P<uint16_t>(a3);
	uint32_t size = U(a4);
	const uint16_t *file = P<uint16_t>(a5);
	if (!ret || size == 0)
		return 0;

	std::string result, data;
	std::string sApp = wideToUtf8(app, wideLen(app));
	std::string sKey = wideToUtf8(key, wideLen(key));
	bool isList = !app || !key;
	bool found = false;
	if (file && readWholeFile(pathFromWide(file), data)) {
		if (data.size() >= 2 && (unsigned char)data[0] == 0xFF &&
		    (unsigned char)data[1] == 0xFE)
			data = iconvert("UTF-8", "UTF-16LE", data.data() + 2, data.size() - 2);
		else
			data = ansiToUtf8(data.data(), data.size());
		found = ini::query(data, app ? &sApp : 0, key ? &sKey : 0, result, isList);
	}
	if (!found && !isList)
		result = ini::trim(wideToUtf8(def, wideLen(def)));

	std::string wide = utf8ToWide(result);
	size_t units = wide.size() / 2;
	size_t room = isList ? (size >= 2 ? size - 2 : 0) : size - 1;
	size_t n = std::min(units, room);
	memcpy(ret, wide.data(), n * 2);
	put16(ret, n * 2, 0);
	if (isList && size >= 2)
		put16(ret, n * 2 + 2, 0);
	return R(n);
}

ZW_FN(k32_GetPrivateProfileIntA) {
	const char *app = P<char>(a0), *key = P<char>(a1), *file = P<char>(a3);
	std::string result, data, sApp = app ? app : "", sKey = key ? key : "";
	bool isList = false;
	if (app && key && file &&
	    ini::load(pathFromAnsi(file), codepageName(0).c_str(), data) &&
	    ini::query(data, &sApp, &sKey, result, isList) && !isList) {
		char *end = 0;
		long v = strtol(result.c_str(), &end, 0);
		if (end != result.c_str())
			return R(v);
	}
	return R(I(a2));
}

ZW_FN(k32_WritePrivateProfileStringA) {
	const char *app = P<char>(a0), *key = P<char>(a1), *value = P<char>(a2),
	           *file = P<char>(a3);
	if (!app || !file) {
		lastError = ERR_INVALID_PARAMETER;
		return 0;
	}
	std::string sApp = app, sKey = key ? key : "", sValue = value ? value : "";
	bool ok = ini::write(pathFromAnsi(file), &sApp, key ? &sKey : 0,
	                     value ? &sValue : 0);
	if (!ok)
		lastError = ERR_ACCESS_DENIED;
	return ok ? 1 : 0;
}

/* ------------------------------------------------------------------------
 * Memory and C strings
 * ---------------------------------------------------------------------- */

ZW_FN(k32_RtlMoveMemory) {
	void *dst = P<void>(a0);
	const void *src = P<void>(a1);
	size_t n = U(a2);
	if (dst && src && n)
		memmove(dst, src, n);
	return 0;
}

ZW_FN(k32_RtlZeroMemory) {
	void *dst = P<void>(a0);
	size_t n = U(a1);
	if (dst && n)
		memset(dst, 0, n);
	return 0;
}

ZW_FN(k32_RtlFillMemory) {
	void *dst = P<void>(a0);
	size_t n = U(a1);
	if (dst && n)
		memset(dst, (int)(a2 & 0xFF), n);
	return 0;
}

ZW_FN(crt_memset) {
	void *dst = P<void>(a0);
	size_t n = U(a2);
	if (dst && n)
		memset(dst, (int)(a1 & 0xFF), n);
	return a0;
}

ZW_FN(crt_memcpy) {
	void *dst = P<void>(a0);
	const void *src = P<void>(a1);
	size_t n = U(a2);
	if (dst && src && n)
		memmove(dst, src, n);
	return a0;
}

ZW_FN(k32_lstrlenA) {
	const char *s = P<char>(a0);
	return s ? R(strlen(s)) : 0;
}

ZW_FN(k32_lstrlenW) { return R(wideLen(P<uint16_t>(a0))); }

ZW_FN(k32_lstrcpyA) {
	char *dst = P<char>(a0);
	const char *src = P<char>(a1);
	if (!dst || !src)
		return 0;
	memmove(dst, src, strlen(src) + 1);
	return a0;
}

ZW_FN(k32_lstrcpynA) {
	char *dst = P<char>(a0);
	const char *src = P<char>(a1);
	int max = I(a2);
	if (!dst || !src || max <= 0)
		return 0;
	size_t n = std::min<size_t>(strlen(src), max - 1);
	memmove(dst, src, n);
	dst[n] = 0;
	return a0;
}

ZW_FN(k32_lstrcatA) {
	char *dst = P<char>(a0);
	const char *src = P<char>(a1);
	if (!dst || !src)
		return 0;
	memmove(dst + strlen(dst), src, strlen(src) + 1);
	return a0;
}

ZW_FN(k32_lstrcmpA) {
	const char *x = P<char>(a0), *y = P<char>(a1);
	int c = strcmp(x ? x : "", y ? y : "");
	return R(c < 0 ? -1 : c > 0 ? 1 : 0);
}

ZW_FN(k32_lstrcmpiA) {
	const char *x = P<char>(a0), *y = P<char>(a1);
	int c = strcasecmp(x ? x : "", y ? y : "");
	return R(c < 0 ? -1 : c > 0 ? 1 : 0);
}

ZW_FN(k32_GlobalAlloc) {
	void *p = lowmem::alloc(U(a1) ? U(a1) : 1);
	if (!p)
		lastError = ERR_NOT_ENOUGH_MEMORY;
	return (V)(uintptr_t)p;
}

ZW_FN(k32_HeapAlloc) {
	void *p = lowmem::alloc(U(a2) ? U(a2) : 1);
	if (!p)
		lastError = ERR_NOT_ENOUGH_MEMORY;
	return (V)(uintptr_t)p;
}

ZW_FN(crt_malloc) { return (V)(uintptr_t)lowmem::alloc(U(a0) ? U(a0) : 1); }

/* GlobalLock: the handle already is the address. */
ZW_FN(k32_identity) { return (V)fixAddr(a0); }
ZW_FN(k32_GlobalUnlock) { return 1; }

ZW_FN(k32_GlobalFree) {
	lowmem::release(P<void>(a0));
	return 0;
}

ZW_FN(k32_HeapFree) {
	lowmem::release(P<void>(a2));
	return 1;
}

ZW_FN(crt_free) {
	lowmem::release(P<void>(a0));
	return 0;
}

ZW_FN(k32_GlobalSize) { return R(lowmem::sizeOf(P<void>(a0))); }
ZW_FN(k32_HeapSize) { return R(lowmem::sizeOf(P<void>(a2))); }
ZW_FN(k32_GetProcessHeap) { return HEAP_PROCESS; }

/* ------------------------------------------------------------------------
 * Code page conversion
 * ---------------------------------------------------------------------- */

ZW_FN(k32_MultiByteToWideChar) {
	unsigned cp = U(a0);
	const char *src = P<char>(a2);
	int cb = I(a3);
	uint16_t *dst = P<uint16_t>(a4);
	int cch = I(a5);
	if (!src || cb == 0 || cch < 0) {
		lastError = ERR_INVALID_PARAMETER;
		return 0;
	}
	size_t n = cb < 0 ? strlen(src) + 1 : (size_t)cb;
	std::string from = codepageName(cp);
	bool lossy = false;
	std::string wide = iconvert("UTF-16LE", from.c_str(), src, n, &lossy);
	/* Text that is not valid in the ANSI code page but is valid UTF-8:
	 * the script handed over an RGSS string as it was. */
	if (lossy && cp <= 3 && isValidUtf8(src, n))
		wide = iconvert("UTF-16LE", "UTF-8", src, n);
	int units = (int)(wide.size() / 2);
	if (cch == 0)
		return R(units);
	if (!dst) {
		lastError = ERR_INVALID_PARAMETER;
		return 0;
	}
	if (units > cch) {
		memcpy(dst, wide.data(), (size_t)cch * 2);
		lastError = ERR_INSUFFICIENT_BUFFER;
		return 0;
	}
	memcpy(dst, wide.data(), wide.size());
	return R(units);
}

ZW_FN(k32_WideCharToMultiByte) {
	unsigned cp = U(a0);
	const uint16_t *src = P<uint16_t>(a2);
	int cch = I(a3);
	char *dst = P<char>(a4);
	int cb = I(a5);
	uint32_t *usedDefault = P<uint32_t>(a7);
	if (!src || cch == 0 || cb < 0) {
		lastError = ERR_INVALID_PARAMETER;
		return 0;
	}
	size_t units = cch < 0 ? wideLen(src) + 1 : (size_t)cch;
	bool lossy = false;
	std::string out = iconvert(codepageName(cp).c_str(), "UTF-16LE",
	                           (const char *)src, units * 2, &lossy);
	if (usedDefault)
		put32(usedDefault, 0, lossy ? 1 : 0);
	if (cb == 0)
		return R(out.size());
	if (!dst) {
		lastError = ERR_INVALID_PARAMETER;
		return 0;
	}
	if (out.size() > (size_t)cb) {
		memcpy(dst, out.data(), (size_t)cb);
		lastError = ERR_INSUFFICIENT_BUFFER;
		return 0;
	}
	memcpy(dst, out.data(), out.size());
	return R(out.size());
}

ZW_FN(k32_GetACP) { return R(ansiCodepage()); }

static unsigned languageId() {
	switch (ansiCodepage()) {
	case 932:
		return 0x0411; /* ja-JP */
	case 936:
		return 0x0804; /* zh-CN */
	case 949:
		return 0x0412; /* ko-KR */
	case 950:
		return 0x0404; /* zh-TW */
	case 1251:
		return 0x0419; /* ru-RU */
	default:
		return 0x0409; /* en-US */
	}
}

ZW_FN(k32_GetLangID) { return R(languageId()); }

/* ------------------------------------------------------------------------
 * Time, process, environment
 * ---------------------------------------------------------------------- */

ZW_FN(k32_GetTickCount) { return R((int32_t)SDL_GetTicks()); }
ZW_FN(k32_GetTickCount64) { return (V)SDL_GetTicks64(); }

ZW_FN(k32_Sleep) {
	uint32_t ms = U(a0);
	if (ms == 0xFFFFFFFFu)
		ms = 1000;
	SDL_Delay(ms);
	return 0;
}

ZW_FN(k32_QueryPerformanceCounter) {
	uint64_t *out = P<uint64_t>(a0);
	if (!out)
		return 0;
	uint64_t v = SDL_GetPerformanceCounter();
	memcpy(out, &v, 8);
	return 1;
}

ZW_FN(k32_QueryPerformanceFrequency) {
	uint64_t *out = P<uint64_t>(a0);
	if (!out)
		return 0;
	uint64_t v = SDL_GetPerformanceFrequency();
	memcpy(out, &v, 8);
	return 1;
}

static void fillSystemTime(void *out, bool local) {
	struct timeval tv;
	gettimeofday(&tv, 0);
	time_t t = tv.tv_sec;
	struct tm tmv;
	if (local)
		localtime_r(&t, &tmv);
	else
		gmtime_r(&t, &tmv);
	put16(out, 0, (uint16_t)(tmv.tm_year + 1900));
	put16(out, 2, (uint16_t)(tmv.tm_mon + 1));
	put16(out, 4, (uint16_t)tmv.tm_wday);
	put16(out, 6, (uint16_t)tmv.tm_mday);
	put16(out, 8, (uint16_t)tmv.tm_hour);
	put16(out, 10, (uint16_t)tmv.tm_min);
	put16(out, 12, (uint16_t)tmv.tm_sec);
	put16(out, 14, (uint16_t)(tv.tv_usec / 1000));
}

ZW_FN(k32_GetLocalTime) {
	if (P<void>(a0))
		fillSystemTime(P<void>(a0), true);
	return 0;
}

ZW_FN(k32_GetSystemTime) {
	if (P<void>(a0))
		fillSystemTime(P<void>(a0), false);
	return 0;
}

ZW_FN(k32_GetLastError) { return R((int32_t)lastError); }

ZW_FN(k32_SetLastError) {
	lastError = U(a0);
	return 0;
}

ZW_FN(k32_GetCurrentProcessId) { return R(getpid()); }
ZW_FN(k32_GetCurrentThreadId) { return R(getpid() + 1); }
ZW_FN(k32_pseudoHandle) { return HANDLE_PSEUDO; }

ZW_FN(k32_GetModuleFileNameA) {
	char *buf = P<char>(a1);
	uint32_t size = U(a2);
	if (!buf || !size)
		return 0;
	std::string p = utf8ToAnsi(winPath(currentDir() + "/" + exeName()));
	copyAnsi(buf, size, p);
	return R(std::min<size_t>(p.size(), size - 1));
}

ZW_FN(k32_GetModuleFileNameW) {
	uint16_t *buf = P<uint16_t>(a1);
	uint32_t size = U(a2);
	if (!buf || !size)
		return 0;
	std::string w = utf8ToWide(winPath(currentDir() + "/" + exeName()));
	size_t n = std::min<size_t>(w.size() / 2, size - 1);
	memcpy(buf, w.data(), n * 2);
	put16(buf, n * 2, 0);
	return R(n);
}

ZW_FN(k32_GetCurrentDirectoryA) {
	uint32_t size = U(a0);
	char *buf = P<char>(a1);
	std::string p = utf8ToAnsi(winPath(currentDir()));
	if (!buf || size <= p.size())
		return R(p.size() + 1);
	copyAnsi(buf, size, p);
	return R(p.size());
}

ZW_FN(k32_SetCurrentDirectoryA) {
	const char *p = P<char>(a0);
	if (!p || chdir(pathFromAnsi(p).c_str()) != 0) {
		lastError = ERR_PATH_NOT_FOUND;
		return 0;
	}
	return 1;
}

/* Directories a game asks Windows for (temp, Windows, system): nothing of
 * the game lives there, the user data directory is the safe answer. */
ZW_FN(k32_GetTempPathA) {
	uint32_t size = U(a0);
	char *buf = P<char>(a1);
	std::string p = utf8ToAnsi(winPath(userDataDir())) + "\\";
	if (!buf || size <= p.size())
		return R(p.size() + 1);
	copyAnsi(buf, size, p);
	return R(p.size());
}

ZW_FN(k32_GetWindowsDirectoryA) {
	char *buf = P<char>(a0);
	uint32_t size = U(a1);
	std::string p = "Z:\\Windows";
	if (!buf || size <= p.size())
		return R(p.size() + 1);
	copyAnsi(buf, size, p);
	return R(p.size());
}

ZW_FN(k32_GetCommandLineA) {
	static char *line = 0;
	if (!line) {
		std::string s = "\"" + exeName() + "\"";
		line = lowmem::dupBytes(s.data(), s.size());
	}
	return (V)(uintptr_t)line;
}

ZW_FN(k32_GetEnvironmentVariableA) {
	const char *name = P<char>(a0);
	char *buf = P<char>(a1);
	uint32_t size = U(a2);
	const char *v = name ? getenv(name) : 0;
	if (!v) {
		lastError = 203; /* ERROR_ENVVAR_NOT_FOUND */
		return 0;
	}
	size_t n = strlen(v);
	if (!buf || size <= n)
		return R(n + 1);
	memcpy(buf, v, n + 1);
	return R(n);
}

ZW_FN(k32_SetEnvironmentVariableA) {
	const char *name = P<char>(a0), *value = P<char>(a1);
	if (!name)
		return 0;
	if (value)
		setenv(name, value, 1);
	else
		unsetenv(name);
	return 1;
}

ZW_FN(k32_GetVersion) {
	/* Windows 7 (6.1, build 7601): what RGSS-era scripts know about. */
	return R((int32_t)(0x1DB10106u));
}

ZW_FN(k32_GetVersionExA) {
	void *info = P<void>(a0);
	if (!info)
		return 0;
	put32(info, 4, 6);    /* dwMajorVersion */
	put32(info, 8, 1);    /* dwMinorVersion */
	put32(info, 12, 7601); /* dwBuildNumber */
	put32(info, 16, 2);   /* VER_PLATFORM_WIN32_NT */
	((char *)info)[20] = 0;
	return 1;
}

ZW_FN(k32_GetComputerNameA) {
	char *buf = P<char>(a0);
	uint32_t *size = P<uint32_t>(a1);
	static const char name[] = "ANDROID";
	if (!buf || !size || get32(size, 0) < sizeof(name)) {
		lastError = 111; /* ERROR_BUFFER_OVERFLOW */
		return 0;
	}
	memcpy(buf, name, sizeof(name));
	put32(size, 0, sizeof(name) - 1);
	return 1;
}

ZW_FN(adv_GetUserNameA) {
	char *buf = P<char>(a0);
	uint32_t *size = P<uint32_t>(a1);
	static const char name[] = "Player";
	if (!buf || !size || get32(size, 0) < sizeof(name)) {
		lastError = ERR_INSUFFICIENT_BUFFER;
		return 0;
	}
	memcpy(buf, name, sizeof(name));
	put32(size, 0, sizeof(name));
	return 1;
}

ZW_FN(k32_MulDiv) {
	int64_t n = I(a0), m = I(a1), d = I(a2);
	if (d == 0)
		return R(-1);
	int64_t r = n * m;
	r = (r >= 0) == (d > 0) ? (r + d / 2) / d : (r - d / 2) / d;
	return R(r);
}

/* Console: a game cannot have one here. What it writes goes to the log. */
ZW_FN(k32_WriteConsoleA) {
	const char *text = P<char>(a1);
	uint32_t n = U(a2);
	uint32_t *written = P<uint32_t>(a3);
	if (text && n)
		logLine("[console] " + ansiToUtf8(text, n));
	if (written)
		put32(written, 0, n);
	return 1;
}

ZW_FN(k32_OutputDebugStringA) {
	const char *text = P<char>(a0);
	if (text)
		logLine("[debug] " + ansiToUtf8(text));
	return 0;
}

/* ------------------------------------------------------------------------
 * Files
 * ---------------------------------------------------------------------- */

static const uint32_t INVALID_HANDLE = 0xFFFFFFFFu;

struct OpenHandle {
	FILE *file;
	std::vector<std::string> names; /* FindFirstFile results (native paths) */
	size_t next;
	OpenHandle() : file(0), next(0) {}
};

static std::map<uint32_t, OpenHandle> openHandles;
static uint32_t nextHandle = 0x00020000;

ZW_FN(k32_GetFileAttributesA) {
	const char *p = P<char>(a0);
	struct stat st;
	if (!p || stat(pathFromAnsi(p).c_str(), &st) != 0) {
		lastError = ERR_FILE_NOT_FOUND;
		return R(-1);
	}
	return S_ISDIR(st.st_mode) ? 0x10 : 0x20;
}

ZW_FN(k32_GetFileAttributesW) {
	const uint16_t *p = P<uint16_t>(a0);
	struct stat st;
	if (!p || stat(pathFromWide(p).c_str(), &st) != 0) {
		lastError = ERR_FILE_NOT_FOUND;
		return R(-1);
	}
	return S_ISDIR(st.st_mode) ? 0x10 : 0x20;
}

static V makeDirectory(const std::string &path) {
	if (mkdir(path.c_str(), 0775) == 0)
		return 1;
	lastError = errno == EEXIST ? ERR_ALREADY_EXISTS : ERR_PATH_NOT_FOUND;
	return 0;
}

ZW_FN(k32_CreateDirectoryA) {
	return P<char>(a0) ? makeDirectory(pathFromAnsi(P<char>(a0))) : 0;
}

ZW_FN(k32_CreateDirectoryW) {
	return P<uint16_t>(a0) ? makeDirectory(pathFromWide(P<uint16_t>(a0))) : 0;
}

static V removePath(const std::string &path, bool dir) {
	int r = dir ? rmdir(path.c_str()) : unlink(path.c_str());
	if (r == 0)
		return 1;
	lastError = errno == ENOENT ? ERR_FILE_NOT_FOUND : ERR_ACCESS_DENIED;
	return 0;
}

ZW_FN(k32_DeleteFileA) {
	return P<char>(a0) ? removePath(pathFromAnsi(P<char>(a0)), false) : 0;
}

ZW_FN(k32_DeleteFileW) {
	return P<uint16_t>(a0) ? removePath(pathFromWide(P<uint16_t>(a0)), false) : 0;
}

ZW_FN(k32_RemoveDirectoryA) {
	return P<char>(a0) ? removePath(pathFromAnsi(P<char>(a0)), true) : 0;
}

static V copyFile(const std::string &from, const std::string &to,
                  bool failIfExists) {
	struct stat st;
	if (failIfExists && stat(to.c_str(), &st) == 0) {
		lastError = ERR_FILE_EXISTS;
		return 0;
	}
	FILE *in = fopen(from.c_str(), "rb");
	if (!in) {
		lastError = ERR_FILE_NOT_FOUND;
		return 0;
	}
	FILE *out = fopen(to.c_str(), "wb");
	if (!out) {
		fclose(in);
		lastError = ERR_ACCESS_DENIED;
		return 0;
	}
	char buf[65536];
	size_t n;
	bool ok = true;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
		if (fwrite(buf, 1, n, out) != n) {
			ok = false;
			break;
		}
	fclose(in);
	if (fclose(out) != 0)
		ok = false;
	if (!ok)
		lastError = ERR_ACCESS_DENIED;
	return ok ? 1 : 0;
}

ZW_FN(k32_CopyFileA) {
	if (!P<char>(a0) || !P<char>(a1))
		return 0;
	return copyFile(pathFromAnsi(P<char>(a0)), pathFromAnsi(P<char>(a1)),
	                I(a2) != 0);
}

ZW_FN(k32_CopyFileW) {
	if (!P<uint16_t>(a0) || !P<uint16_t>(a1))
		return 0;
	return copyFile(pathFromWide(P<uint16_t>(a0)), pathFromWide(P<uint16_t>(a1)),
	                I(a2) != 0);
}

ZW_FN(k32_MoveFileA) {
	if (!P<char>(a0) || !P<char>(a1))
		return 0;
	std::string from = pathFromAnsi(P<char>(a0)), to = pathFromAnsi(P<char>(a1));
	if (rename(from.c_str(), to.c_str()) == 0)
		return 1;
	lastError = errno == ENOENT ? ERR_FILE_NOT_FOUND : ERR_ACCESS_DENIED;
	return 0;
}

static V createFile(const std::string &path, uint32_t access,
                    uint32_t creation) {
	const bool wantWrite = (access & 0x40000000u) != 0;
	const bool wantRead = (access & 0x80000000u) != 0 || !wantWrite;
	struct stat st;
	const bool exists = stat(path.c_str(), &st) == 0;
	const char *mode = 0;
	switch (creation) {
	case 1: /* CREATE_NEW */
		if (exists) {
			lastError = ERR_FILE_EXISTS;
			return R(-1);
		}
		mode = wantRead ? "w+b" : "wb";
		break;
	case 2: /* CREATE_ALWAYS */
		mode = wantRead ? "w+b" : "wb";
		break;
	case 3: /* OPEN_EXISTING */
		if (!exists) {
			lastError = ERR_FILE_NOT_FOUND;
			return R(-1);
		}
		mode = wantWrite ? "r+b" : "rb";
		break;
	case 4: /* OPEN_ALWAYS */
		mode = exists ? (wantWrite ? "r+b" : "rb") : (wantRead ? "w+b" : "wb");
		break;
	case 5: /* TRUNCATE_EXISTING */
		if (!exists) {
			lastError = ERR_FILE_NOT_FOUND;
			return R(-1);
		}
		mode = wantRead ? "w+b" : "wb";
		break;
	default:
		lastError = ERR_INVALID_PARAMETER;
		return R(-1);
	}
	FILE *f = fopen(path.c_str(), mode);
	if (!f) {
		lastError = errno == ENOENT ? ERR_PATH_NOT_FOUND : ERR_ACCESS_DENIED;
		return R(-1);
	}
	uint32_t h = nextHandle++;
	openHandles[h].file = f;
	lastError = (exists && (creation == 2 || creation == 4)) ? ERR_ALREADY_EXISTS : 0;
	return h;
}

ZW_FN(k32_CreateFileA) {
	if (!P<char>(a0)) {
		lastError = ERR_INVALID_PARAMETER;
		return R(-1);
	}
	return createFile(pathFromAnsi(P<char>(a0)), U(a1), U(a4));
}

ZW_FN(k32_CreateFileW) {
	if (!P<uint16_t>(a0)) {
		lastError = ERR_INVALID_PARAMETER;
		return R(-1);
	}
	return createFile(pathFromWide(P<uint16_t>(a0)), U(a1), U(a4));
}

static FILE *fileOf(V handle) {
	std::map<uint32_t, OpenHandle>::iterator it = openHandles.find(U(handle));
	return it == openHandles.end() ? 0 : it->second.file;
}

ZW_FN(k32_ReadFile) {
	FILE *f = fileOf(a0);
	void *buf = P<void>(a1);
	uint32_t *done = P<uint32_t>(a3);
	if (done)
		put32(done, 0, 0);
	if (!f || !buf) {
		lastError = ERR_INVALID_HANDLE;
		return 0;
	}
	size_t n = fread(buf, 1, U(a2), f);
	if (done)
		put32(done, 0, (uint32_t)n);
	return 1;
}

ZW_FN(k32_WriteFile) {
	FILE *f = fileOf(a0);
	const void *buf = P<void>(a1);
	uint32_t *done = P<uint32_t>(a3);
	if (done)
		put32(done, 0, 0);
	if (!f || !buf) {
		lastError = ERR_INVALID_HANDLE;
		return 0;
	}
	size_t n = fwrite(buf, 1, U(a2), f);
	if (done)
		put32(done, 0, (uint32_t)n);
	return n == U(a2) ? 1 : 0;
}

ZW_FN(k32_SetFilePointer) {
	FILE *f = fileOf(a0);
	if (!f) {
		lastError = ERR_INVALID_HANDLE;
		return R(-1);
	}
	int32_t *high = P<int32_t>(a2);
	int64_t offset = I(a1);
	if (high)
		offset = ((int64_t)(int32_t)get32(high, 0) << 32) | (uint32_t)I(a1);
	int whence = U(a3) == 1 ? SEEK_CUR : U(a3) == 2 ? SEEK_END : SEEK_SET;
	if (fseeko(f, (off_t)offset, whence) != 0) {
		lastError = ERR_INVALID_PARAMETER;
		return R(-1);
	}
	off_t pos = ftello(f);
	if (high)
		put32(high, 0, (uint32_t)((uint64_t)pos >> 32));
	return R((int32_t)(uint32_t)pos);
}

ZW_FN(k32_GetFileSize) {
	FILE *f = fileOf(a0);
	if (!f) {
		lastError = ERR_INVALID_HANDLE;
		return R(-1);
	}
	fflush(f);
	struct stat st;
	if (fstat(fileno(f), &st) != 0)
		return R(-1);
	if (P<uint32_t>(a1))
		put32(P<uint32_t>(a1), 0, (uint32_t)((uint64_t)st.st_size >> 32));
	return R((int32_t)(uint32_t)st.st_size);
}

ZW_FN(k32_FlushFileBuffers) {
	FILE *f = fileOf(a0);
	if (f)
		fflush(f);
	return f ? 1 : 0;
}

/* Also closes mutexes, events and the like, which are only numbers here. */
ZW_FN(k32_CloseHandle) {
	std::map<uint32_t, OpenHandle>::iterator it = openHandles.find(U(a0));
	if (it != openHandles.end()) {
		if (it->second.file)
			fclose(it->second.file);
		openHandles.erase(it);
	}
	return 1;
}

static bool wildcardMatch(const char *pattern, const char *text) {
	while (*pattern) {
		if (*pattern == '*') {
			while (*pattern == '*')
				pattern++;
			if (!*pattern)
				return true;
			for (; *text; text++)
				if (wildcardMatch(pattern, text))
					return true;
			return false;
		}
		if (!*text)
			return false;
		if (*pattern != '?' &&
		    tolower((unsigned char)*pattern) != tolower((unsigned char)*text))
			return false;
		pattern++;
		text++;
	}
	return !*text;
}

static void fillFindData(void *data, const std::string &path) {
	memset(data, 0, 320);
	struct stat st;
	bool ok = stat(path.c_str(), &st) == 0;
	put32(data, 0, ok && S_ISDIR(st.st_mode) ? 0x10 : 0x20);
	if (ok) {
		uint64_t ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
		for (size_t off = 4; off <= 20; off += 8) {
			put32(data, off, (uint32_t)ft);
			put32(data, off + 4, (uint32_t)(ft >> 32));
		}
		put32(data, 28, (uint32_t)((uint64_t)st.st_size >> 32));
		put32(data, 32, (uint32_t)st.st_size);
	}
	size_t slash = path.rfind('/');
	std::string name = utf8ToAnsi(slash == std::string::npos ? path : path.substr(slash + 1));
	copyAnsi((char *)data + 44, 260, name);
}

ZW_FN(k32_FindFirstFileA) {
	const char *pattern = P<char>(a0);
	void *data = P<void>(a1);
	if (!pattern || !data) {
		lastError = ERR_INVALID_PARAMETER;
		return R(-1);
	}
	std::string p = localPath(ansiToUtf8(pattern));
	size_t slash = p.rfind('/');
	std::string dir = slash == std::string::npos ? "." : p.substr(0, slash);
	std::string mask = slash == std::string::npos ? p : p.substr(slash + 1);
	if (dir.empty())
		dir = "/";
	if (mask == "*.*")
		mask = "*";
	dir = resolveCase(dir);

	OpenHandle h;
	DIR *d = opendir(dir.c_str());
	if (d) {
		struct dirent *e;
		while ((e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			if (wildcardMatch(mask.c_str(), e->d_name))
				h.names.push_back(dir + "/" + e->d_name);
		}
		closedir(d);
	}
	if (h.names.empty()) {
		lastError = d ? ERR_FILE_NOT_FOUND : ERR_PATH_NOT_FOUND;
		return R(-1);
	}
	std::sort(h.names.begin(), h.names.end());
	fillFindData(data, h.names[0]);
	h.next = 1;
	uint32_t id = nextHandle++;
	openHandles[id] = h;
	return id;
}

ZW_FN(k32_FindNextFileA) {
	std::map<uint32_t, OpenHandle>::iterator it = openHandles.find(U(a0));
	void *data = P<void>(a1);
	if (it == openHandles.end() || !data) {
		lastError = ERR_INVALID_HANDLE;
		return 0;
	}
	if (it->second.next >= it->second.names.size()) {
		lastError = ERR_NO_MORE_FILES;
		return 0;
	}
	fillFindData(data, it->second.names[it->second.next++]);
	return 1;
}

/* ------------------------------------------------------------------------
 * Keyboard and mouse
 * ---------------------------------------------------------------------- */

/* Windows virtual key -> up to two SDL scancodes (0 = none). */
static void vkToScancodes(unsigned vk, int &first, int &second) {
	first = second = 0;
	if (vk >= 0x41 && vk <= 0x5A) {
		first = SDL_SCANCODE_A + (vk - 0x41);
		return;
	}
	if (vk >= 0x31 && vk <= 0x39) {
		first = SDL_SCANCODE_1 + (vk - 0x31);
		return;
	}
	if (vk >= 0x61 && vk <= 0x69) {
		first = SDL_SCANCODE_KP_1 + (vk - 0x61);
		return;
	}
	if (vk >= 0x70 && vk <= 0x7B) {
		first = SDL_SCANCODE_F1 + (vk - 0x70);
		return;
	}
	if (vk >= 0x7C && vk <= 0x87) {
		first = SDL_SCANCODE_F13 + (vk - 0x7C);
		return;
	}
	switch (vk) {
	case 0x08: first = SDL_SCANCODE_BACKSPACE; break;
	case 0x09: first = SDL_SCANCODE_TAB; break;
	case 0x0D: first = SDL_SCANCODE_RETURN; second = SDL_SCANCODE_KP_ENTER; break;
	case 0x10: first = SDL_SCANCODE_LSHIFT; second = SDL_SCANCODE_RSHIFT; break;
	case 0x11: first = SDL_SCANCODE_LCTRL; second = SDL_SCANCODE_RCTRL; break;
	case 0x12: first = SDL_SCANCODE_LALT; second = SDL_SCANCODE_RALT; break;
	case 0x13: first = SDL_SCANCODE_PAUSE; break;
	case 0x14: first = SDL_SCANCODE_CAPSLOCK; break;
	case 0x1B: first = SDL_SCANCODE_ESCAPE; second = SDL_SCANCODE_AC_BACK; break;
	case 0x20: first = SDL_SCANCODE_SPACE; break;
	case 0x21: first = SDL_SCANCODE_PAGEUP; break;
	case 0x22: first = SDL_SCANCODE_PAGEDOWN; break;
	case 0x23: first = SDL_SCANCODE_END; break;
	case 0x24: first = SDL_SCANCODE_HOME; break;
	case 0x25: first = SDL_SCANCODE_LEFT; break;
	case 0x26: first = SDL_SCANCODE_UP; break;
	case 0x27: first = SDL_SCANCODE_RIGHT; break;
	case 0x28: first = SDL_SCANCODE_DOWN; break;
	case 0x2C: first = SDL_SCANCODE_PRINTSCREEN; break;
	case 0x2D: first = SDL_SCANCODE_INSERT; break;
	case 0x2E: first = SDL_SCANCODE_DELETE; break;
	case 0x30: first = SDL_SCANCODE_0; break;
	case 0x5B: first = SDL_SCANCODE_LGUI; break;
	case 0x5C: first = SDL_SCANCODE_RGUI; break;
	case 0x5D: first = SDL_SCANCODE_APPLICATION; break;
	case 0x60: first = SDL_SCANCODE_KP_0; break;
	case 0x6A: first = SDL_SCANCODE_KP_MULTIPLY; break;
	case 0x6B: first = SDL_SCANCODE_KP_PLUS; break;
	case 0x6D: first = SDL_SCANCODE_KP_MINUS; break;
	case 0x6E: first = SDL_SCANCODE_KP_PERIOD; break;
	case 0x6F: first = SDL_SCANCODE_KP_DIVIDE; break;
	case 0x90: first = SDL_SCANCODE_NUMLOCKCLEAR; break;
	case 0x91: first = SDL_SCANCODE_SCROLLLOCK; break;
	case 0xA0: first = SDL_SCANCODE_LSHIFT; break;
	case 0xA1: first = SDL_SCANCODE_RSHIFT; break;
	case 0xA2: first = SDL_SCANCODE_LCTRL; break;
	case 0xA3: first = SDL_SCANCODE_RCTRL; break;
	case 0xA4: first = SDL_SCANCODE_LALT; break;
	case 0xA5: first = SDL_SCANCODE_RALT; break;
	case 0xBA: first = SDL_SCANCODE_SEMICOLON; break;
	case 0xBB: first = SDL_SCANCODE_EQUALS; break;
	case 0xBC: first = SDL_SCANCODE_COMMA; break;
	case 0xBD: first = SDL_SCANCODE_MINUS; break;
	case 0xBE: first = SDL_SCANCODE_PERIOD; break;
	case 0xBF: first = SDL_SCANCODE_SLASH; break;
	case 0xC0: first = SDL_SCANCODE_GRAVE; break;
	case 0xDB: first = SDL_SCANCODE_LEFTBRACKET; break;
	case 0xDC: first = SDL_SCANCODE_BACKSLASH; break;
	case 0xDD: first = SDL_SCANCODE_RIGHTBRACKET; break;
	case 0xDE: first = SDL_SCANCODE_APOSTROPHE; break;
	default: break;
	}
}

static bool keyDown(unsigned vk) {
#ifndef ZRPGM_WIN32_STANDALONE
	switch (vk) {
	case 0x01: return EventThread::mouseState.buttons[SDL_BUTTON_LEFT];
	case 0x02: return EventThread::mouseState.buttons[SDL_BUTTON_RIGHT];
	case 0x04: return EventThread::mouseState.buttons[SDL_BUTTON_MIDDLE];
	case 0x05: return EventThread::mouseState.buttons[SDL_BUTTON_X1];
	case 0x06: return EventThread::mouseState.buttons[SDL_BUTTON_X2];
	default: break;
	}
	int first, second;
	vkToScancodes(vk, first, second);
	if (first && EventThread::keyStates[first])
		return true;
	if (second && EventThread::keyStates[second])
		return true;
#endif
	return false;
}

static bool asyncSeen[256];
static bool toggleState[256];
static bool toggleLast[256];

ZW_FN(u32_GetAsyncKeyState) {
	unsigned vk = U(a0) & 0xFF;
	bool down = keyDown(vk);
	/* bit 0: went down since the last time somebody asked */
	int32_t r = down ? (int16_t)0x8000 : 0;
	if (down && !asyncSeen[vk])
		r |= 1;
	asyncSeen[vk] = down;
	return R(r);
}

ZW_FN(u32_GetKeyState) {
	unsigned vk = U(a0) & 0xFF;
	bool down = keyDown(vk);
	if (down && !toggleLast[vk])
		toggleState[vk] = !toggleState[vk];
	toggleLast[vk] = down;
	int32_t r = (down ? (int16_t)0xFF80 : 0) | (toggleState[vk] ? 1 : 0);
	return R(r);
}

ZW_FN(u32_GetKeyboardState) {
	uint8_t *out = P<uint8_t>(a0);
	if (!out)
		return 0;
	for (unsigned vk = 0; vk < 256; vk++) {
		bool down = keyDown(vk);
		if (down && !toggleLast[vk])
			toggleState[vk] = !toggleState[vk];
		toggleLast[vk] = down;
		out[vk] = (down ? 0x80 : 0) | (toggleState[vk] ? 1 : 0);
	}
	return 1;
}

ZW_FN(u32_GetCursorPos) {
	void *pt = P<void>(a0);
	if (!pt)
		return 0;
	int x = 0, y = 0;
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState) {
		x = shState->input().mouseX();
		y = shState->input().mouseY();
	}
#endif
	put32(pt, 0, (uint32_t)x);
	put32(pt, 4, (uint32_t)y);
	return 1;
}

static int cursorCounter = 0;

ZW_FN(u32_ShowCursor) {
	cursorCounter += I(a0) ? 1 : -1;
	return R(cursorCounter);
}

/* ------------------------------------------------------------------------
 * The game window
 *
 * There is one window and it is the whole screen: the desktop has the
 * size of the game, the window has no border and sits at 0,0. Scripts
 * that centre or resize the window end up asking for what already is.
 * ---------------------------------------------------------------------- */

static bool isGameWindowClass(const std::string &cls) {
	return cls.empty() || cls == "RGSS Player";
}

ZW_FN(u32_FindWindowA) {
	const char *cls = P<char>(a0);
	return isGameWindowClass(cls ? cls : "") ? HWND_GAME : 0;
}

ZW_FN(u32_FindWindowW) {
	const uint16_t *cls = P<uint16_t>(a0);
	return isGameWindowClass(wideToUtf8(cls, wideLen(cls))) ? HWND_GAME : 0;
}

ZW_FN(u32_FindWindowExA) {
	const char *cls = P<char>(a2);
	if (U(a0) != 0 && U(a0) != HWND_DESKTOP)
		return 0;
	if (U(a1) != 0)
		return 0; /* asking for the one after ours: there is none */
	return isGameWindowClass(cls ? cls : "") ? HWND_GAME : 0;
}

ZW_FN(u32_gameWindow) { return HWND_GAME; }
ZW_FN(u32_GetDesktopWindow) { return HWND_DESKTOP; }
ZW_FN(u32_true) { return 1; }
ZW_FN(u32_false) { return 0; }

static void fillRect(void *rect) {
	int w, h;
	gameSize(w, h);
	put32(rect, 0, 0);
	put32(rect, 4, 0);
	put32(rect, 8, (uint32_t)w);
	put32(rect, 12, (uint32_t)h);
}

ZW_FN(u32_GetRect) {
	if (!P<void>(a1))
		return 0;
	fillRect(P<void>(a1));
	return 1;
}

ZW_FN(u32_GetWindowThreadProcessId) {
	if (P<void>(a1))
		put32(P<void>(a1), 0, (uint32_t)getpid());
	return R(getpid() + 1);
}

ZW_FN(u32_GetClassNameA) {
	char *buf = P<char>(a1);
	int size = I(a2);
	static const std::string name = "RGSS Player";
	if (!buf || size <= 0)
		return 0;
	copyAnsi(buf, (size_t)size, name);
	return R(std::min<size_t>(name.size(), (size_t)size - 1));
}

static std::string windowTitle() {
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState) {
		if (!shState->config().windowTitle.empty())
			return shState->config().windowTitle;
		return shState->config().game.title;
	}
#endif
	return "Game";
}

ZW_FN(u32_GetWindowTextA) {
	char *buf = P<char>(a1);
	int size = I(a2);
	if (!buf || size <= 0)
		return 0;
	std::string t = utf8ToAnsi(windowTitle());
	copyAnsi(buf, (size_t)size, t);
	return R(std::min<size_t>(t.size(), (size_t)size - 1));
}

ZW_FN(u32_GetWindowTextLengthA) { return R(utf8ToAnsi(windowTitle()).size()); }

static std::map<int32_t, uint32_t> windowLongs;

static uint32_t windowLong(int32_t index) {
	std::map<int32_t, uint32_t>::iterator it = windowLongs.find(index);
	if (it != windowLongs.end())
		return it->second;
	switch (index) {
	case -16: /* GWL_STYLE: visible, caption, system menu, minimize box */
		return 0x14CA0000u;
	case -20: /* GWL_EXSTYLE */
		return 0x00000100u;
	default:
		return 0;
	}
}

ZW_FN(u32_GetWindowLongA) { return R((int32_t)windowLong(I(a1))); }

ZW_FN(u32_SetWindowLongA) {
	uint32_t old = windowLong(I(a1));
	windowLongs[I(a1)] = U(a2);
	return R((int32_t)old);
}

ZW_FN(u32_GetSystemMetrics) {
	int w, h;
	gameSize(w, h);
	switch (I(a0)) {
	case 0:  /* SM_CXSCREEN */
	case 16: /* SM_CXFULLSCREEN */
	case 61: /* SM_CXMAXIMIZED */
	case 78: /* SM_CXVIRTUALSCREEN */
		return R(w);
	case 1:  /* SM_CYSCREEN */
	case 17: /* SM_CYFULLSCREEN */
	case 62: /* SM_CYMAXIMIZED */
	case 79: /* SM_CYVIRTUALSCREEN */
		return R(h);
	case 19: /* SM_MOUSEPRESENT */
		return 1;
	case 43: /* SM_CMOUSEBUTTONS */
		return 3;
	case 80: /* SM_CMONITORS */
		return 1;
	case 95: /* SM_MAXIMUMTOUCHES */
		return 10;
	default: /* borders, caption, frames, menu: the window has none */
		return 0;
	}
}

ZW_FN(u32_SystemParametersInfoA) {
	void *out = P<void>(a2);
	switch (U(a0)) {
	case 0x0030: /* SPI_GETWORKAREA */
		if (!out)
			return 0;
		fillRect(out);
		return 1;
	case 0x000A: /* SPI_GETKEYBOARDSPEED */
		if (!out)
			return 0;
		put32(out, 0, 31);
		return 1;
	case 0x0016: /* SPI_GETKEYBOARDDELAY */
		if (!out)
			return 0;
		put32(out, 0, 1);
		return 1;
	default:
		return 0;
	}
}

ZW_FN(u32_GetDC) { return HDC_GAME; }

ZW_FN(gdi_GetDeviceCaps) {
	int w, h;
	gameSize(w, h);
	switch (I(a1)) {
	case 8:   /* HORZRES */
	case 118: /* DESKTOPHORZRES */
		return R(w);
	case 10:  /* VERTRES */
	case 117: /* DESKTOPVERTRES */
		return R(h);
	case 12: /* BITSPIXEL */
		return 32;
	case 14: /* PLANES */
		return 1;
	case 88: /* LOGPIXELSX */
	case 90: /* LOGPIXELSY */
		return 96;
	case 116: /* VREFRESH */
		return 60;
	default:
		return 0;
	}
}

ZW_FN(u32_EnumDisplaySettingsA) {
	void *mode = P<void>(a2);
	int32_t index = I(a1);
	if (!mode || (index != 0 && index != -1 && index != -2))
		return 0;
	int w, h;
	gameSize(w, h);
	put32(mode, 104, 32);          /* dmBitsPerPel */
	put32(mode, 108, (uint32_t)w); /* dmPelsWidth */
	put32(mode, 112, (uint32_t)h); /* dmPelsHeight */
	put32(mode, 120, 60);          /* dmDisplayFrequency */
	return 1;
}

ZW_FN(u32_GetSystemMenu) { return HMENU_GAME; }
ZW_FN(u32_GetKeyboardLayout) { return R((int32_t)(0x04090000u | languageId())); }
ZW_FN(u32_GetDoubleClickTime) { return 500; }

/* WM_CLOSE and "close" from the system menu end the game. */
static V windowMessage(uint32_t msg, uint32_t wparam) {
#ifndef ZRPGM_WIN32_STANDALONE
	if (shState && (msg == 0x0010 || (msg == 0x0112 && (wparam & 0xFFF0) == 0xF060)))
		shState->rtData().rqTerm.set();
#endif
	return 0;
}

ZW_FN(u32_SendMessageA) { return windowMessage(U(a1), U(a2)); }

ZW_FN(u32_PostMessageA) {
	windowMessage(U(a1), U(a2));
	return 1;
}

static V showMessageBox(const std::string &text, const std::string &caption,
                        uint32_t type) {
	enum { IDOK = 1, IDCANCEL, IDABORT, IDRETRY, IDIGNORE, IDYES, IDNO };
	struct Button {
		int id;
		const char *label;
	};
	static const Button sets[6][3] = {
	    {{IDOK, "OK"}, {0, 0}, {0, 0}},
	    {{IDOK, "OK"}, {IDCANCEL, "Cancel"}, {0, 0}},
	    {{IDABORT, "Abort"}, {IDRETRY, "Retry"}, {IDIGNORE, "Ignore"}},
	    {{IDYES, "Yes"}, {IDNO, "No"}, {IDCANCEL, "Cancel"}},
	    {{IDYES, "Yes"}, {IDNO, "No"}, {0, 0}},
	    {{IDRETRY, "Retry"}, {IDCANCEL, "Cancel"}, {0, 0}}};
	uint32_t kind = type & 0xF;
	if (kind > 5)
		kind = 0;

	SDL_MessageBoxButtonData buttons[3];
	int count = 0;
	for (int i = 0; i < 3 && sets[kind][i].id; i++) {
		buttons[count].flags = i == 0 ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0;
		if (sets[kind][i].id == IDCANCEL || (kind == 4 && sets[kind][i].id == IDNO))
			buttons[count].flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
		buttons[count].buttonid = sets[kind][i].id;
		buttons[count].text = sets[kind][i].label;
		count++;
	}
	uint32_t icon = type & 0xF0;
	SDL_MessageBoxData data;
	memset(&data, 0, sizeof(data));
	data.flags = icon == 0x10 ? SDL_MESSAGEBOX_ERROR
	             : icon == 0x30 ? SDL_MESSAGEBOX_WARNING
	                            : SDL_MESSAGEBOX_INFORMATION;
#ifndef ZRPGM_WIN32_STANDALONE
	data.window = shState ? shState->sdlWindow() : 0;
#endif
	data.title = caption.c_str();
	data.message = text.c_str();
	data.numbuttons = count;
	data.buttons = buttons;

	int hit = sets[kind][0].id;
	logLine("[win32] MessageBox: " + caption + ": " + text);
	if (SDL_ShowMessageBox(&data, &hit) < 0 || hit <= 0)
		hit = sets[kind][0].id;
	javaCallDone("MessageBox");
	return R(hit);
}

ZW_FN(u32_MessageBoxA) {
	return showMessageBox(ansiToUtf8(P<char>(a1)), ansiToUtf8(P<char>(a2)), U(a3));
}

ZW_FN(u32_MessageBoxW) {
	const uint16_t *text = P<uint16_t>(a1), *caption = P<uint16_t>(a2);
	return showMessageBox(wideToUtf8(text, wideLen(text)),
	                      wideToUtf8(caption, wideLen(caption)), U(a3));
}

/* ------------------------------------------------------------------------
 * Clipboard
 * ---------------------------------------------------------------------- */

static std::vector<void *> clipboardBlocks;

ZW_FN(u32_IsClipboardFormatAvailable) {
	uint32_t format = U(a0);
	if (format != 1 && format != 13)
		return 0;
	bool has = SDL_HasClipboardText() == SDL_TRUE;
	javaCallDone("clipboard");
	return has ? 1 : 0;
}

ZW_FN(u32_GetClipboardData) {
	uint32_t format = U(a0);
	if (format != 1 && format != 13)
		return 0;
	char *text = SDL_GetClipboardText();
	javaCallDone("clipboard");
	if (!text)
		return 0;
	std::string s = text;
	SDL_free(text);
	std::string out = format == 13 ? utf8ToWide(s) : utf8ToAnsi(s);
	char *block = lowmem::dupBytes(out.data(), out.size());
	if (block)
		clipboardBlocks.push_back(block);
	return (V)(uintptr_t)block;
}

ZW_FN(u32_SetClipboardData) {
	uint32_t format = U(a0);
	void *data = P<void>(a1);
	if (!data || (format != 1 && format != 13))
		return 0;
	std::string s = format == 13
	                    ? wideToUtf8((const uint16_t *)data, wideLen((const uint16_t *)data))
	                    : ansiToUtf8((const char *)data);
	SDL_SetClipboardText(s.c_str());
	javaCallDone("clipboard");
	return a1;
}

ZW_FN(u32_EmptyClipboard) {
	SDL_SetClipboardText("");
	javaCallDone("clipboard");
	return 1;
}

ZW_FN(u32_CloseClipboard) {
	for (size_t i = 0; i < clipboardBlocks.size(); i++)
		lowmem::release(clipboardBlocks[i]);
	clipboardBlocks.clear();
	return 1;
}

/* ------------------------------------------------------------------------
 * Shell, fonts, registry, multimedia timer
 * ---------------------------------------------------------------------- */

static V shellOpen(const std::string &target) {
	if (target.compare(0, 7, "http://") == 0 || target.compare(0, 8, "https://") == 0 ||
	    target.compare(0, 7, "mailto:") == 0) {
		SDL_OpenURL(target.c_str());
		javaCallDone("link");
		return 33; /* above 32 = worked */
	}
	lastError = ERR_FILE_NOT_FOUND;
	return 31; /* SE_ERR_NOASSOC */
}

ZW_FN(shl_ShellExecuteA) { return shellOpen(ansiToUtf8(P<char>(a2))); }

ZW_FN(shl_ShellExecuteW) {
	const uint16_t *file = P<uint16_t>(a2);
	return shellOpen(wideToUtf8(file, wideLen(file)));
}

/* Every "special folder" is the user data directory. */
ZW_FN(shl_SHGetFolderPathA) {
	char *buf = P<char>(a4);
	if (!buf)
		return R((int32_t)0x80070057u);
	copyAnsi(buf, 260, utf8ToAnsi(winPath(userDataDir())));
	return 0;
}

ZW_FN(shl_SHGetSpecialFolderPathA) {
	char *buf = P<char>(a1);
	if (!buf)
		return 0;
	copyAnsi(buf, 260, utf8ToAnsi(winPath(userDataDir())));
	return 1;
}

/* Makes a font file usable by name, like AddFontResource does. The path is
 * the one the game gives, relative to the game folder. */
static V addFont(const std::string &utf8Path) {
#ifndef ZRPGM_WIN32_STANDALONE
	if (!shState)
		return 0;
	std::string p = localPath(utf8Path);
	std::string cwd = currentDir() + "/";
	if (p.compare(0, cwd.size(), cwd) == 0)
		p.erase(0, cwd.size());
	try {
		SDL_RWops ops;
		shState->fileSystem().openReadRaw(ops, p.c_str(), false);
		shState->fontState().initFontSetCB(ops, p);
		SDL_RWclose(&ops);
		return 1;
	} catch (...) {
		logLine("[win32] AddFontResource: could not load " + p);
	}
#endif
	return 0;
}

ZW_FN(gdi_AddFontResourceA) { return addFont(ansiToUtf8(P<char>(a0))); }

ZW_FN(gdi_AddFontResourceW) {
	const uint16_t *p = P<uint16_t>(a0);
	return addFont(wideToUtf8(p, wideLen(p)));
}

/* There is no registry: every key is absent, nothing can be written. */
ZW_FN(adv_regNotFound) { return ERR_FILE_NOT_FOUND; }
ZW_FN(adv_regDenied) { return ERR_ACCESS_DENIED; }
ZW_FN(adv_RegCloseKey) { return 0; }

ZW_FN(any_zero) { return 0; }

/* ------------------------------------------------------------------------
 * wfcrypt.dll (WF-RGSS script library)
 *
 * encrypt/decrypt(buffer, nb, nk, iv, key, length): Rijndael with a block
 * of nb words and a key of nk words (4, 6 or 8 each), CBC, in place.
 * Returns non-zero when it worked.
 * ---------------------------------------------------------------------- */

namespace rijndael {

static uint8_t sbox[256], inverse[256];
static uint8_t mul9[256], mul11[256], mul13[256], mul14[256];
static bool ready = false;

static inline uint8_t xtime(uint8_t a) {
	return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1B : 0));
}

static uint8_t mul(uint8_t a, int b) {
	uint8_t r = 0;
	while (b) {
		if (b & 1)
			r ^= a;
		a = xtime(a);
		b >>= 1;
	}
	return r;
}

static inline uint8_t rotl8(uint8_t v, int n) {
	return (uint8_t)((v << n) | (v >> (8 - n)));
}

static void init() {
	if (ready)
		return;
	uint8_t p = 1, q = 1;
	do {
		p = (uint8_t)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1B : 0));
		q ^= (uint8_t)(q << 1);
		q ^= (uint8_t)(q << 2);
		q ^= (uint8_t)(q << 4);
		if (q & 0x80)
			q ^= 0x09;
		uint8_t x = (uint8_t)(q ^ rotl8(q, 1) ^ rotl8(q, 2) ^ rotl8(q, 3) ^ rotl8(q, 4));
		sbox[p] = (uint8_t)(x ^ 0x63);
	} while (p != 1);
	sbox[0] = 0x63;
	for (int i = 0; i < 256; i++)
		inverse[sbox[i]] = (uint8_t)i;
	for (int i = 0; i < 256; i++) {
		mul9[i] = mul((uint8_t)i, 9);
		mul11[i] = mul((uint8_t)i, 11);
		mul13[i] = mul((uint8_t)i, 13);
		mul14[i] = mul((uint8_t)i, 14);
	}
	ready = true;
}

struct Context {
	int nb, nk, rounds;
	int shift[4];
	uint8_t words[15 * 8][4]; /* (rounds + 1) * nb round key words */
};

static bool setup(Context &c, int nb, int nk, const uint8_t *key) {
	if ((nb != 4 && nb != 6 && nb != 8) || (nk != 4 && nk != 6 && nk != 8))
		return false;
	init();
	c.nb = nb;
	c.nk = nk;
	c.rounds = std::max(nb, nk) + 6;
	c.shift[0] = 0;
	c.shift[1] = 1;
	c.shift[2] = nb == 8 ? 3 : 2;
	c.shift[3] = nb == 8 ? 4 : 3;
	const int total = nb * (c.rounds + 1);
	for (int i = 0; i < nk; i++)
		memcpy(c.words[i], key + 4 * i, 4);
	uint8_t rcon = 1;
	for (int i = nk; i < total; i++) {
		uint8_t t[4];
		memcpy(t, c.words[i - 1], 4);
		if (i % nk == 0) {
			uint8_t first = t[0];
			t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[first];
			rcon = xtime(rcon);
		} else if (nk > 6 && i % nk == 4) {
			for (int j = 0; j < 4; j++)
				t[j] = sbox[t[j]];
		}
		for (int j = 0; j < 4; j++)
			c.words[i][j] = (uint8_t)(c.words[i - nk][j] ^ t[j]);
	}
	return true;
}

static inline void addRoundKey(const Context &c, uint8_t s[4][8], int round) {
	for (int col = 0; col < c.nb; col++)
		for (int row = 0; row < 4; row++)
			s[row][col] ^= c.words[round * c.nb + col][row];
}

static void encryptBlock(const Context &c, uint8_t *block) {
	uint8_t s[4][8], line[8];
	for (int col = 0; col < c.nb; col++)
		for (int row = 0; row < 4; row++)
			s[row][col] = block[row + 4 * col];
	addRoundKey(c, s, 0);
	for (int round = 1; round <= c.rounds; round++) {
		for (int row = 0; row < 4; row++)
			for (int col = 0; col < c.nb; col++)
				s[row][col] = sbox[s[row][col]];
		for (int row = 1; row < 4; row++) {
			for (int col = 0; col < c.nb; col++)
				line[col] = s[row][(col + c.shift[row]) % c.nb];
			memcpy(s[row], line, (size_t)c.nb);
		}
		if (round != c.rounds)
			for (int col = 0; col < c.nb; col++) {
				uint8_t b0 = s[0][col], b1 = s[1][col], b2 = s[2][col], b3 = s[3][col];
				s[0][col] = (uint8_t)(xtime(b0) ^ xtime(b1) ^ b1 ^ b2 ^ b3);
				s[1][col] = (uint8_t)(b0 ^ xtime(b1) ^ xtime(b2) ^ b2 ^ b3);
				s[2][col] = (uint8_t)(b0 ^ b1 ^ xtime(b2) ^ xtime(b3) ^ b3);
				s[3][col] = (uint8_t)(xtime(b0) ^ b0 ^ b1 ^ b2 ^ xtime(b3));
			}
		addRoundKey(c, s, round);
	}
	for (int col = 0; col < c.nb; col++)
		for (int row = 0; row < 4; row++)
			block[row + 4 * col] = s[row][col];
}

static void decryptBlock(const Context &c, uint8_t *block) {
	uint8_t s[4][8], line[8];
	for (int col = 0; col < c.nb; col++)
		for (int row = 0; row < 4; row++)
			s[row][col] = block[row + 4 * col];
	addRoundKey(c, s, c.rounds);
	for (int round = c.rounds - 1; round >= 0; round--) {
		for (int row = 1; row < 4; row++) {
			for (int col = 0; col < c.nb; col++)
				line[(col + c.shift[row]) % c.nb] = s[row][col];
			memcpy(s[row], line, (size_t)c.nb);
		}
		for (int row = 0; row < 4; row++)
			for (int col = 0; col < c.nb; col++)
				s[row][col] = inverse[s[row][col]];
		addRoundKey(c, s, round);
		if (round == 0)
			continue;
		for (int col = 0; col < c.nb; col++) {
			uint8_t b0 = s[0][col], b1 = s[1][col], b2 = s[2][col], b3 = s[3][col];
			s[0][col] = (uint8_t)(mul14[b0] ^ mul11[b1] ^ mul13[b2] ^ mul9[b3]);
			s[1][col] = (uint8_t)(mul9[b0] ^ mul14[b1] ^ mul11[b2] ^ mul13[b3]);
			s[2][col] = (uint8_t)(mul13[b0] ^ mul9[b1] ^ mul14[b2] ^ mul11[b3]);
			s[3][col] = (uint8_t)(mul11[b0] ^ mul13[b1] ^ mul9[b2] ^ mul14[b3]);
		}
	}
	for (int col = 0; col < c.nb; col++)
		for (int row = 0; row < 4; row++)
			block[row + 4 * col] = s[row][col];
}

static bool cbc(uint8_t *data, size_t length, int nb, int nk, const uint8_t *iv,
                const uint8_t *key, bool encrypt) {
	Context c;
	if (!data || !iv || !key || !setup(c, nb, nk, key))
		return false;
	const size_t block = (size_t)nb * 4;
	if (length % block)
		return false;
	uint8_t previous[32], saved[32];
	memcpy(previous, iv, block);
	for (size_t off = 0; off < length; off += block) {
		uint8_t *b = data + off;
		if (encrypt) {
			for (size_t i = 0; i < block; i++)
				b[i] ^= previous[i];
			encryptBlock(c, b);
			memcpy(previous, b, block);
		} else {
			memcpy(saved, b, block);
			decryptBlock(c, b);
			for (size_t i = 0; i < block; i++)
				b[i] ^= previous[i];
			memcpy(previous, saved, block);
		}
	}
	return true;
}

} // namespace rijndael

static V wfcrypt(V buffer, V nb, V nk, V iv, V key, V length, bool encrypt) {
	bool ok = rijndael::cbc(P<uint8_t>(buffer), U(length), I(nb), I(nk),
	                        P<uint8_t>(iv), P<uint8_t>(key), encrypt);
	if (!ok)
		lastError = ERR_INVALID_PARAMETER;
	return ok ? 1 : 0;
}

ZW_FN(wfcrypt_encrypt) { return wfcrypt(a0, a1, a2, a3, a4, a5, true); }
ZW_FN(wfcrypt_decrypt) { return wfcrypt(a0, a1, a2, a3, a4, a5, false); }

/* ------------------------------------------------------------------------
 * The table
 * ---------------------------------------------------------------------- */

struct Entry {
	const char *dll;
	const char *name;
	MINIFFI_FUNC fn;
};

static const Entry entries[] = {
    /* kernel32: INI */
    {"kernel32", "GetPrivateProfileStringA", k32_GetPrivateProfileStringA},
    {"kernel32", "GetPrivateProfileStringW", k32_GetPrivateProfileStringW},
    {"kernel32", "GetPrivateProfileIntA", k32_GetPrivateProfileIntA},
    {"kernel32", "WritePrivateProfileStringA", k32_WritePrivateProfileStringA},
    /* kernel32: memory and strings */
    {"kernel32", "RtlMoveMemory", k32_RtlMoveMemory},
    {"kernel32", "RtlCopyMemory", k32_RtlMoveMemory},
    {"kernel32", "RtlZeroMemory", k32_RtlZeroMemory},
    {"kernel32", "RtlFillMemory", k32_RtlFillMemory},
    {"ntdll", "RtlMoveMemory", k32_RtlMoveMemory},
    {"ntdll", "RtlZeroMemory", k32_RtlZeroMemory},
    {"ntdll", "RtlFillMemory", k32_RtlFillMemory},
    {"msvcrt", "memcpy", crt_memcpy},
    {"msvcrt", "memmove", crt_memcpy},
    {"msvcrt", "memset", crt_memset},
    {"msvcrt", "malloc", crt_malloc},
    {"msvcrt", "free", crt_free},
    {"msvcrt", "strlen", k32_lstrlenA},
    {"msvcrt", "strcpy", k32_lstrcpyA},
    {"msvcrt", "_getpid", k32_GetCurrentProcessId},
    {"kernel32", "lstrlenA", k32_lstrlenA},
    {"kernel32", "lstrlenW", k32_lstrlenW},
    {"kernel32", "lstrcpyA", k32_lstrcpyA},
    {"kernel32", "lstrcpynA", k32_lstrcpynA},
    {"kernel32", "lstrcatA", k32_lstrcatA},
    {"kernel32", "lstrcmpA", k32_lstrcmpA},
    {"kernel32", "lstrcmpiA", k32_lstrcmpiA},
    {"kernel32", "GlobalAlloc", k32_GlobalAlloc},
    {"kernel32", "GlobalLock", k32_identity},
    {"kernel32", "GlobalUnlock", k32_GlobalUnlock},
    {"kernel32", "GlobalFree", k32_GlobalFree},
    {"kernel32", "GlobalSize", k32_GlobalSize},
    {"kernel32", "LocalAlloc", k32_GlobalAlloc},
    {"kernel32", "LocalLock", k32_identity},
    {"kernel32", "LocalUnlock", k32_GlobalUnlock},
    {"kernel32", "LocalFree", k32_GlobalFree},
    {"kernel32", "LocalSize", k32_GlobalSize},
    {"kernel32", "GetProcessHeap", k32_GetProcessHeap},
    {"kernel32", "HeapAlloc", k32_HeapAlloc},
    {"kernel32", "HeapFree", k32_HeapFree},
    {"kernel32", "HeapSize", k32_HeapSize},
    /* kernel32: text */
    {"kernel32", "MultiByteToWideChar", k32_MultiByteToWideChar},
    {"kernel32", "WideCharToMultiByte", k32_WideCharToMultiByte},
    {"kernel32", "GetACP", k32_GetACP},
    {"kernel32", "GetOEMCP", k32_GetACP},
    {"kernel32", "GetUserDefaultLangID", k32_GetLangID},
    {"kernel32", "GetSystemDefaultLangID", k32_GetLangID},
    {"kernel32", "GetUserDefaultLCID", k32_GetLangID},
    {"kernel32", "GetSystemDefaultLCID", k32_GetLangID},
    {"kernel32", "GetThreadLocale", k32_GetLangID},
    {"kernel32", "GetUserDefaultUILanguage", k32_GetLangID},
    {"kernel32", "GetSystemDefaultUILanguage", k32_GetLangID},
    /* kernel32: time, process, environment */
    {"kernel32", "GetTickCount", k32_GetTickCount},
    {"kernel32", "GetTickCount64", k32_GetTickCount64},
    {"kernel32", "Sleep", k32_Sleep},
    {"kernel32", "SleepEx", k32_Sleep},
    {"kernel32", "QueryPerformanceCounter", k32_QueryPerformanceCounter},
    {"kernel32", "QueryPerformanceFrequency", k32_QueryPerformanceFrequency},
    {"kernel32", "GetLocalTime", k32_GetLocalTime},
    {"kernel32", "GetSystemTime", k32_GetSystemTime},
    {"kernel32", "GetLastError", k32_GetLastError},
    {"kernel32", "SetLastError", k32_SetLastError},
    {"kernel32", "GetCurrentProcessId", k32_GetCurrentProcessId},
    {"kernel32", "GetCurrentThreadId", k32_GetCurrentThreadId},
    {"kernel32", "GetCurrentProcess", k32_pseudoHandle},
    {"kernel32", "GetCurrentThread", k32_pseudoHandle},
    {"kernel32", "GetModuleHandleA", k32_pseudoHandle},
    {"kernel32", "GetModuleHandleW", k32_pseudoHandle},
    {"kernel32", "GetModuleFileNameA", k32_GetModuleFileNameA},
    {"kernel32", "GetModuleFileNameW", k32_GetModuleFileNameW},
    {"kernel32", "GetCurrentDirectoryA", k32_GetCurrentDirectoryA},
    {"kernel32", "SetCurrentDirectoryA", k32_SetCurrentDirectoryA},
    {"kernel32", "GetTempPathA", k32_GetTempPathA},
    {"kernel32", "GetWindowsDirectoryA", k32_GetWindowsDirectoryA},
    {"kernel32", "GetSystemDirectoryA", k32_GetWindowsDirectoryA},
    {"kernel32", "GetCommandLineA", k32_GetCommandLineA},
    {"kernel32", "GetEnvironmentVariableA", k32_GetEnvironmentVariableA},
    {"kernel32", "SetEnvironmentVariableA", k32_SetEnvironmentVariableA},
    {"kernel32", "GetVersion", k32_GetVersion},
    {"kernel32", "GetVersionExA", k32_GetVersionExA},
    {"kernel32", "GetComputerNameA", k32_GetComputerNameA},
    {"kernel32", "MulDiv", k32_MulDiv},
    {"kernel32", "IsDebuggerPresent", u32_false},
    {"kernel32", "SetErrorMode", u32_false},
    {"kernel32", "CreateMutexA", k32_pseudoHandle},
    {"kernel32", "OpenMutexA", u32_false},
    {"kernel32", "ReleaseMutex", u32_true},
    {"kernel32", "CreateEventA", k32_pseudoHandle},
    {"kernel32", "SetEvent", u32_true},
    {"kernel32", "WaitForSingleObject", u32_false},
    {"kernel32", "SetPriorityClass", u32_true},
    {"kernel32", "SetThreadPriority", u32_true},
    {"kernel32", "SetProcessAffinityMask", u32_true},
    {"kernel32", "SetThreadAffinityMask", u32_true},
    {"kernel32", "SetThreadExecutionState", u32_true},
    /* kernel32: console */
    {"kernel32", "AllocConsole", u32_true},
    {"kernel32", "FreeConsole", u32_true},
    {"kernel32", "AttachConsole", u32_false},
    {"kernel32", "GetConsoleWindow", u32_false},
    {"kernel32", "SetConsoleTitleA", u32_true},
    {"kernel32", "SetConsoleTitleW", u32_true},
    {"kernel32", "SetConsoleOutputCP", u32_true},
    {"kernel32", "SetConsoleCP", u32_true},
    {"kernel32", "SetConsoleTextAttribute", u32_true},
    {"kernel32", "SetConsoleCtrlHandler", u32_true},
    {"kernel32", "GetStdHandle", k32_pseudoHandle},
    {"kernel32", "WriteConsoleA", k32_WriteConsoleA},
    {"kernel32", "OutputDebugStringA", k32_OutputDebugStringA},
    /* kernel32: files */
    {"kernel32", "GetFileAttributesA", k32_GetFileAttributesA},
    {"kernel32", "GetFileAttributesW", k32_GetFileAttributesW},
    {"kernel32", "SetFileAttributesA", u32_true},
    {"kernel32", "SetFileAttributesW", u32_true},
    {"kernel32", "CreateDirectoryA", k32_CreateDirectoryA},
    {"kernel32", "CreateDirectoryW", k32_CreateDirectoryW},
    {"kernel32", "RemoveDirectoryA", k32_RemoveDirectoryA},
    {"kernel32", "DeleteFileA", k32_DeleteFileA},
    {"kernel32", "DeleteFileW", k32_DeleteFileW},
    {"kernel32", "CopyFileA", k32_CopyFileA},
    {"kernel32", "CopyFileW", k32_CopyFileW},
    {"kernel32", "MoveFileA", k32_MoveFileA},
    {"kernel32", "CreateFileA", k32_CreateFileA},
    {"kernel32", "CreateFileW", k32_CreateFileW},
    {"kernel32", "ReadFile", k32_ReadFile},
    {"kernel32", "WriteFile", k32_WriteFile},
    {"kernel32", "SetFilePointer", k32_SetFilePointer},
    {"kernel32", "GetFileSize", k32_GetFileSize},
    {"kernel32", "FlushFileBuffers", k32_FlushFileBuffers},
    {"kernel32", "CloseHandle", k32_CloseHandle},
    {"kernel32", "FindFirstFileA", k32_FindFirstFileA},
    {"kernel32", "FindNextFileA", k32_FindNextFileA},
    {"kernel32", "FindClose", k32_CloseHandle},
    /* user32: input */
    {"user32", "GetAsyncKeyState", u32_GetAsyncKeyState},
    {"user32", "GetKeyState", u32_GetKeyState},
    {"user32", "GetKeyboardState", u32_GetKeyboardState},
    {"user32", "keybd_event", any_zero},
    {"user32", "mouse_event", any_zero},
    {"user32", "GetKeyboardLayout", u32_GetKeyboardLayout},
    {"user32", "GetCursorPos", u32_GetCursorPos},
    {"user32", "SetCursorPos", u32_true},
    {"user32", "ShowCursor", u32_ShowCursor},
    {"user32", "ClipCursor", u32_true},
    {"user32", "GetDoubleClickTime", u32_GetDoubleClickTime},
    {"user32", "RegisterHotKey", u32_true},
    {"user32", "UnregisterHotKey", u32_true},
    /* user32: window */
    {"user32", "FindWindowA", u32_FindWindowA},
    {"user32", "FindWindowW", u32_FindWindowW},
    {"user32", "FindWindowExA", u32_FindWindowExA},
    {"user32", "GetActiveWindow", u32_gameWindow},
    {"user32", "GetForegroundWindow", u32_gameWindow},
    {"user32", "GetFocus", u32_gameWindow},
    {"user32", "SetActiveWindow", u32_gameWindow},
    {"user32", "SetFocus", u32_gameWindow},
    {"user32", "SetForegroundWindow", u32_true},
    {"user32", "BringWindowToTop", u32_true},
    {"user32", "GetDesktopWindow", u32_GetDesktopWindow},
    {"user32", "IsWindow", u32_true},
    {"user32", "IsWindowVisible", u32_true},
    {"user32", "IsWindowEnabled", u32_true},
    {"user32", "IsIconic", u32_false},
    {"user32", "IsZoomed", u32_false},
    {"user32", "GetWindowThreadProcessId", u32_GetWindowThreadProcessId},
    {"user32", "GetClassNameA", u32_GetClassNameA},
    {"user32", "GetWindowTextA", u32_GetWindowTextA},
    {"user32", "GetWindowTextLengthA", u32_GetWindowTextLengthA},
    {"user32", "SetWindowTextA", u32_true},
    {"user32", "SetWindowTextW", u32_true},
    {"user32", "GetWindowRect", u32_GetRect},
    {"user32", "GetClientRect", u32_GetRect},
    {"user32", "ClientToScreen", u32_true},
    {"user32", "ScreenToClient", u32_true},
    {"user32", "AdjustWindowRect", u32_true},
    {"user32", "AdjustWindowRectEx", u32_true},
    {"user32", "MoveWindow", u32_true},
    {"user32", "SetWindowPos", u32_true},
    {"user32", "ShowWindow", u32_true},
    {"user32", "UpdateWindow", u32_true},
    {"user32", "InvalidateRect", u32_true},
    {"user32", "EnableWindow", u32_false},
    {"user32", "FlashWindow", u32_false},
    {"user32", "GetWindowLongA", u32_GetWindowLongA},
    {"user32", "GetWindowLongW", u32_GetWindowLongA},
    {"user32", "SetWindowLongA", u32_SetWindowLongA},
    {"user32", "SetWindowLongW", u32_SetWindowLongA},
    {"user32", "GetSystemMetrics", u32_GetSystemMetrics},
    {"user32", "SystemParametersInfoA", u32_SystemParametersInfoA},
    {"user32", "SystemParametersInfoW", u32_SystemParametersInfoA},
    {"user32", "GetDC", u32_GetDC},
    {"user32", "GetWindowDC", u32_GetDC},
    {"user32", "ReleaseDC", u32_true},
    {"user32", "EnumDisplaySettingsA", u32_EnumDisplaySettingsA},
    {"user32", "ChangeDisplaySettingsA", any_zero},
    {"user32", "GetSystemMenu", u32_GetSystemMenu},
    {"user32", "EnableMenuItem", u32_true},
    {"user32", "DeleteMenu", u32_true},
    {"user32", "RemoveMenu", u32_true},
    {"user32", "DrawMenuBar", u32_true},
    {"user32", "SetTimer", u32_true},
    {"user32", "KillTimer", u32_true},
    /* user32: messages */
    {"user32", "MessageBoxA", u32_MessageBoxA},
    {"user32", "MessageBoxW", u32_MessageBoxW},
    {"user32", "MessageBeep", u32_true},
    {"user32", "PeekMessageA", u32_false},
    {"user32", "PeekMessageW", u32_false},
    {"user32", "GetMessageA", u32_false},
    {"user32", "TranslateMessage", u32_false},
    {"user32", "DispatchMessageA", any_zero},
    {"user32", "DispatchMessageW", any_zero},
    {"user32", "SendMessageA", u32_SendMessageA},
    {"user32", "SendMessageW", u32_SendMessageA},
    {"user32", "PostMessageA", u32_PostMessageA},
    {"user32", "PostMessageW", u32_PostMessageA},
    /* user32: clipboard */
    {"user32", "OpenClipboard", u32_true},
    {"user32", "CloseClipboard", u32_CloseClipboard},
    {"user32", "EmptyClipboard", u32_EmptyClipboard},
    {"user32", "GetClipboardData", u32_GetClipboardData},
    {"user32", "SetClipboardData", u32_SetClipboardData},
    {"user32", "IsClipboardFormatAvailable", u32_IsClipboardFormatAvailable},
    /* gdi32 */
    {"gdi32", "AddFontResourceA", gdi_AddFontResourceA},
    {"gdi32", "AddFontResourceW", gdi_AddFontResourceW},
    {"gdi32", "AddFontResourceExA", gdi_AddFontResourceA},
    {"gdi32", "AddFontResourceExW", gdi_AddFontResourceW},
    {"gdi32", "RemoveFontResourceA", u32_true},
    {"gdi32", "RemoveFontResourceW", u32_true},
    {"gdi32", "RemoveFontResourceExA", u32_true},
    {"gdi32", "GetDeviceCaps", gdi_GetDeviceCaps},
    {"gdi32", "DeleteObject", u32_true},
    /* shell32 */
    {"shell32", "ShellExecuteA", shl_ShellExecuteA},
    {"shell32", "ShellExecuteW", shl_ShellExecuteW},
    {"shell32", "SHGetFolderPathA", shl_SHGetFolderPathA},
    {"shell32", "SHGetSpecialFolderPathA", shl_SHGetSpecialFolderPathA},
    /* advapi32 */
    {"advapi32", "GetUserNameA", adv_GetUserNameA},
    {"advapi32", "RegOpenKeyA", adv_regNotFound},
    {"advapi32", "RegOpenKeyExA", adv_regNotFound},
    {"advapi32", "RegQueryValueExA", adv_regNotFound},
    {"advapi32", "RegDeleteValueA", adv_regNotFound},
    {"advapi32", "RegCreateKeyA", adv_regDenied},
    {"advapi32", "RegCreateKeyExA", adv_regDenied},
    {"advapi32", "RegSetValueExA", adv_regDenied},
    {"advapi32", "RegCloseKey", adv_RegCloseKey},
    /* winmm */
    {"winmm", "timeGetTime", k32_GetTickCount},
    {"winmm", "timeBeginPeriod", any_zero},
    {"winmm", "timeEndPeriod", any_zero},
    /* DLLs shipped with games */
    {"wfcrypt", "encrypt", wfcrypt_encrypt},
    {"wfcrypt", "decrypt", wfcrypt_decrypt},
};

static const char *const systemDlls[] = {
    "kernel32", "user32",   "gdi32",    "advapi32", "shell32",  "winmm",
    "msvcrt",   "ntdll",    "comdlg32", "comctl32", "imm32",    "ole32",
    "oleaut32", "shlwapi",  "version",  "wininet",  "ws2_32",   "wsock32",
    "urlmon",   "psapi",    "dwmapi",   "uxtheme",  "gdiplus",  "opengl32",
    "dinput8",  "dinput",   "dsound",   "kernelbase", "msimg32", "winhttp",
    "crypt32",  "iphlpapi", "netapi32", "setupapi", "hid",      "powrprof",
    "userenv",  "secur32",  "shcore",   "winspool", "mpr",      "bcrypt"};

static bool isSystemDll(const std::string &dll) {
	for (size_t i = 0; i < sizeof(systemDlls) / sizeof(systemDlls[0]); i++)
		if (dll == systemDlls[i])
			return true;
	return dll.compare(0, 6, "xinput") == 0 || dll.compare(0, 5, "msvcr") == 0 ||
	       dll.compare(0, 5, "msvcp") == 0 || dll.compare(0, 7, "api-ms-") == 0 ||
	       dll.compare(0, 8, "ucrtbase") == 0 || dll.compare(0, 3, "d3d") == 0 ||
	       dll.compare(0, 4, "rgss") == 0;
}

static std::unordered_map<std::string, MINIFFI_FUNC> &lookupTable() {
	static std::unordered_map<std::string, MINIFFI_FUNC> table;
	if (table.empty())
		for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++)
			table[std::string(entries[i].dll) + "!" + entries[i].name] = entries[i].fn;
	return table;
}

/* "System\\Foo.DLL" -> "foo" */
static std::string dllKey(const char *dll) {
	std::string s = dll ? dll : "";
	size_t slash = s.find_last_of("/\\");
	if (slash != std::string::npos)
		s.erase(0, slash + 1);
	std::transform(s.begin(), s.end(), s.begin(), ::tolower);
	if (s.size() > 4 && s.compare(s.size() - 4, 4, ".dll") == 0)
		s.erase(s.size() - 4);
	return s;
}

static std::vector<std::string> missingList;
static std::set<std::string> missingSet;

void zrpgmWin32ReportMissing(const std::string &dll, const std::string &func) {
	std::string key = dll + "!" + func;
	if (!missingSet.insert(key).second)
		return;
	missingList.push_back(key);
	logLine("[win32] not implemented, returns 0: " + key);
	FILE *f = fopen("zrpgm_win32_missing.txt", missingList.size() == 1 ? "w" : "a");
	if (f) {
		fprintf(f, "%s\n", key.c_str());
		fclose(f);
	}
}

void zrpgmWin32Resolve(const char *dll, const char *func,
                       ZrpgmWin32Resolution &out) {
	std::unordered_map<std::string, MINIFFI_FUNC> &table = lookupTable();
	out.dll = dllKey(dll);
	std::string name = func ? func : "";
	std::unordered_map<std::string, MINIFFI_FUNC>::iterator it =
	    table.find(out.dll + "!" + name);
	/* Like Win32API itself, try the ANSI name when the bare one is absent */
	if (it == table.end())
		it = table.find(out.dll + "!" + name + "A");
	if (it != table.end()) {
		out.fn = it->second;
		out.kind = ZW32_IMPLEMENTED;
		return;
	}
	out.fn = any_zero;
	out.kind = isSystemDll(out.dll) ? ZW32_SYSTEM_STUB : ZW32_FOREIGN_STUB;
}

/* ------------------------------------------------------------------------
 * Ruby side: module ZRPGM
 * ---------------------------------------------------------------------- */

#ifndef ZRPGM_WIN32_STANDALONE

/* Generated from zrpgm_prelude.rb at build time (see meson.build). */
#include "zrpgm_prelude.rb.xxd"

static VALUE zrpgmWin32Missing(VALUE self) {
	VALUE ary = rb_ary_new();
	for (size_t i = 0; i < missingList.size(); i++)
		rb_ary_push(ary, rb_utf8_str_new_cstr(missingList[i].c_str()));
	return ary;
}

static VALUE zrpgmAnsiCodepage(VALUE self) { return UINT2NUM(ansiCodepage()); }

static VALUE zrpgmSetAnsiCodepage(VALUE self, VALUE cp) {
	configuredAcp = NUM2UINT(cp);
	return cp;
}

/* ZRPGM.native_path("Z:\\dir\\File.TXT") -> the file on disk */
static VALUE zrpgmNativePath(VALUE self, VALUE path) {
	StringValue(path);
	std::string p = resolveCase(localPath(std::string(RSTRING_PTR(path), RSTRING_LEN(path))));
	return rb_utf8_str_new(p.data(), p.size());
}

/* ZRPGM.windows_path("/dir/file") -> "Z:\\dir\\file" */
static VALUE zrpgmWindowsPath(VALUE self, VALUE path) {
	StringValue(path);
	std::string p = winPath(std::string(RSTRING_PTR(path), RSTRING_LEN(path)));
	return rb_utf8_str_new(p.data(), p.size());
}

static VALUE zrpgmUserDataDir(VALUE self) {
	std::string p = userDataDir();
	return rb_utf8_str_new(p.data(), p.size());
}

/* ---- Files that live inside the game's archives --------------------------
 *
 * A game packed for Android keeps its big files (pictures, music, the
 * RGSS archive) inside the APK or a data file, where the engine reads them
 * in place. Ruby's own File and Dir only see the disk, so the prelude asks
 * here: does this path exist in the archives, and, when a script really
 * wants to open it, copy it out to the game folder first. */

/* Path as a script wrote it -> path relative to the game folder, in the
 * letter case the archives use. Empty when it points outside the game. */
static std::string archiveName(const std::string &anyPath) {
	std::string p = localPath(anyPath);
	std::string cwd = currentDir() + "/";
	if (p.compare(0, cwd.size(), cwd) == 0)
		p.erase(0, cwd.size());
	while (p.size() > 1 && p[p.size() - 1] == '/')
		p.erase(p.size() - 1);
	if (p.empty() || p[0] == '/' || !shState)
		return std::string();
	return shState->fileSystem().desensitize(p.c_str());
}

/* 0 = not there, 1 = file, 2 = directory */
static int archiveKind(const std::string &name) {
	PHYSFS_Stat st;
	if (name.empty() || !PHYSFS_stat(name.c_str(), &st))
		return 0;
	return st.filetype == PHYSFS_FILETYPE_DIRECTORY ? 2 : 1;
}

static bool makeParents(const std::string &path) {
	for (size_t pos = path.find('/', 1); pos != std::string::npos; pos = path.find('/', pos + 1)) {
		std::string dir = path.substr(0, pos);
		if (mkdir(dir.c_str(), 0775) != 0 && errno != EEXIST)
			return false;
	}
	return true;
}

/* Where the copies go: a folder beside the game folder, never inside it.
 * The game folder then holds only what shipped loose and what the game
 * itself wrote, and that is what the application backs up for the player
 * (SaveSync.java); a copy of a picture is neither. The application empties
 * this folder when the game is updated. */
static std::string archiveCopyDir() {
	static std::string dir;
	if (dir.empty()) {
		dir = currentDir();
		while (dir.size() > 1 && dir[dir.size() - 1] == '/')
			dir.erase(dir.size() - 1);
		dir += ".copies";
	}
	return dir;
}

static bool copyOutOfArchive(const std::string &name, const std::string &dest) {
	PHYSFS_File *in = PHYSFS_openRead(name.c_str());
	if (!in)
		return false;
	std::string partial = dest + ".zrpgm-part";
	bool ok = makeParents(dest);
	FILE *out = ok ? fopen(partial.c_str(), "wb") : 0;
	if (!out)
		ok = false;
	std::vector<char> buf(256 * 1024);
	while (ok) {
		PHYSFS_sint64 n = PHYSFS_readBytes(in, buf.data(), buf.size());
		if (n < 0)
			ok = false;
		if (n <= 0)
			break;
		if (fwrite(buf.data(), 1, (size_t)n, out) != (size_t)n)
			ok = false;
	}
	PHYSFS_close(in);
	if (out && fclose(out) != 0)
		ok = false;
	if (ok && rename(partial.c_str(), dest.c_str()) != 0)
		ok = false;
	if (!ok)
		unlink(partial.c_str());
	else
		logLine("[zrpgm] copied out of the game archives: " + name);
	return ok;
}

/* ZRPGM.archive_kind(path) -> nil, :file or :directory */
static VALUE zrpgmArchiveKind(VALUE self, VALUE path) {
	if (!RB_TYPE_P(path, T_STRING))
		return Qnil;
	int kind = archiveKind(archiveName(std::string(RSTRING_PTR(path), RSTRING_LEN(path))));
	if (kind == 0)
		return Qnil;
	return ID2SYM(rb_intern(kind == 2 ? "directory" : "file"));
}

/* ZRPGM.file_path(path) -> like native_path, and when the file is only in
 * the archives, the path of a copy of it on disk (made now if there is
 * none, or if the one there is of another size). */
static VALUE zrpgmFilePath(VALUE self, VALUE path) {
	StringValue(path);
	std::string given(RSTRING_PTR(path), RSTRING_LEN(path));
	std::string p = resolveCase(localPath(given));
	struct stat st;
	if (stat(p.c_str(), &st) != 0) {
		std::string name = archiveName(given);
		PHYSFS_Stat inside;
		if (!name.empty() && PHYSFS_stat(name.c_str(), &inside) &&
		    inside.filetype != PHYSFS_FILETYPE_DIRECTORY) {
			std::string copy = archiveCopyDir() + "/" + name;
			bool have = stat(copy.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
			            (inside.filesize < 0 || (PHYSFS_sint64)st.st_size == inside.filesize);
			if (have || copyOutOfArchive(name, copy))
				p = copy;
		}
	}
	return rb_utf8_str_new(p.data(), p.size());
}

/* ZRPGM.archive_entries(dir) -> names inside a directory, archives included */
static VALUE zrpgmArchiveEntries(VALUE self, VALUE path) {
	VALUE ary = rb_ary_new();
	if (!RB_TYPE_P(path, T_STRING))
		return ary;
	std::string given(RSTRING_PTR(path), RSTRING_LEN(path));
	std::string name = given == "." || given == "./" ? std::string("") : archiveName(given);
	if (name.empty() && !(given == "." || given == "./"))
		return ary;
	char **list = PHYSFS_enumerateFiles(name.c_str());
	if (!list)
		return ary;
	for (char **i = list; *i; i++)
		rb_ary_push(ary, rb_utf8_str_new_cstr(*i));
	PHYSFS_freeList(list);
	return ary;
}

static VALUE zrpgmAddFont(VALUE self, VALUE path) {
	StringValue(path);
	return addFont(std::string(RSTRING_PTR(path), RSTRING_LEN(path))) ? Qtrue : Qfalse;
}

static VALUE zrpgmLog(VALUE self, VALUE text) {
	StringValue(text);
	logLine(std::string(RSTRING_PTR(text), RSTRING_LEN(text)));
	return Qnil;
}

/* True if a call into Java left an exception pending on this thread (and
 * clears it). For the trace in zrpgm_prelude.rb; always false off Android. */
static VALUE zrpgmJavaFailed(VALUE self) {
#ifdef __ANDROID__
	JNIEnv *env = AndroidJni::env();
	if (env && env->ExceptionCheck()) {
		env->ExceptionClear();
		return Qtrue;
	}
#endif
	return Qfalse;
}

static VALUE zrpgmReportMissing(VALUE self, VALUE dll, VALUE func) {
	StringValue(dll);
	StringValue(func);
	zrpgmWin32ReportMissing(dllKey(StringValueCStr(dll)), StringValueCStr(func));
	return Qnil;
}

void zrpgmWin32BindingInit() {
	if (shState && shState->config().ansiCodepage > 0)
		zrpgmWin32SetAnsiCodepage((unsigned)shState->config().ansiCodepage);
	/* fixed now, while the current directory is still the game folder */
	archiveCopyDir();

	VALUE mod = rb_define_module("ZRPGM");
	rb_define_module_function(mod, "win32_missing", RUBY_METHOD_FUNC(zrpgmWin32Missing), 0);
	rb_define_module_function(mod, "ansi_codepage", RUBY_METHOD_FUNC(zrpgmAnsiCodepage), 0);
	rb_define_module_function(mod, "ansi_codepage=", RUBY_METHOD_FUNC(zrpgmSetAnsiCodepage), 1);
	rb_define_module_function(mod, "native_path", RUBY_METHOD_FUNC(zrpgmNativePath), 1);
	rb_define_module_function(mod, "windows_path", RUBY_METHOD_FUNC(zrpgmWindowsPath), 1);
	rb_define_module_function(mod, "user_data_dir", RUBY_METHOD_FUNC(zrpgmUserDataDir), 0);
	rb_define_module_function(mod, "archive_kind", RUBY_METHOD_FUNC(zrpgmArchiveKind), 1);
	rb_define_module_function(mod, "file_path", RUBY_METHOD_FUNC(zrpgmFilePath), 1);
	rb_define_module_function(mod, "archive_entries", RUBY_METHOD_FUNC(zrpgmArchiveEntries), 1);
	rb_define_module_function(mod, "add_font", RUBY_METHOD_FUNC(zrpgmAddFont), 1);
	rb_define_module_function(mod, "log", RUBY_METHOD_FUNC(zrpgmLog), 1);
	rb_define_module_function(mod, "report_missing", RUBY_METHOD_FUNC(zrpgmReportMissing), 2);
	rb_define_module_function(mod, "java_failed?", RUBY_METHOD_FUNC(zrpgmJavaFailed), 0);

	int state = 0;
	VALUE code = rb_utf8_str_new((const char *)___zrpgm_prelude_rb, ___zrpgm_prelude_rb_len);
	VALUE args[] = {code, Qnil, rb_utf8_str_new_cstr("zrpgm_prelude.rb")};
	struct Call {
		static VALUE run(VALUE a) {
			VALUE *v = (VALUE *)a;
			return rb_funcall2(rb_eval_string("self"), rb_intern("eval"), 3, v);
		}
	};
	rb_protect(Call::run, (VALUE)args, &state);
	if (state) {
		VALUE err = rb_errinfo();
		rb_set_errinfo(Qnil);
		VALUE msg = rb_funcall(err, rb_intern("full_message"), 0);
		logLine(std::string("[zrpgm] prelude failed: ") + StringValueCStr(msg));
	}
}

#endif // ZRPGM_WIN32_STANDALONE
