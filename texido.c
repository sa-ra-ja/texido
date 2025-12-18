#define UNICODE
#define _UNICODE
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>
#include <windows.h>

static char *wide_to_ascii_dup(const wchar_t *ws) {

  if (!ws)
    return NULL;

  // Validate ASCII only
  for (const wchar_t *p = ws; *p; ++p) {
    if (*p > 0x7F) {
      fwprintf(stderr, L"Non-ASCII character in argument: '%ls'\n", ws);
      ExitProcess(1);
    }
  }

  // Convert to narrow (ACP is fine since we already validated ASCII)
  int bytes = WideCharToMultiByte(CP_ACP, 0, ws, -1, NULL, 0, NULL, NULL);
  if (bytes <= 0) {
    fwprintf(stderr, L"WideCharToMultiByte size failed\n");
    ExitProcess(1);
  }

  char *out = (char *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)bytes);
  if (!out) {
    fwprintf(stderr, L"OOM\n");
    ExitProcess(1);
  }

  if (!WideCharToMultiByte(CP_ACP, 0, ws, -1, out, bytes, NULL, NULL)) {
    fwprintf(stderr, L"WideCharToMultiByte convert failed\n");
    ExitProcess(1);
  }
  return out;
}

static void die_win(const wchar_t *what) {
  DWORD e = GetLastError();
  fwprintf(stderr, L"%s failed. GetLastError=%lu\n", what, e);
  ExitProcess(1);
}

static uint8_t *read_entire_file(const wchar_t *path, size_t *out_size) {
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE)
    die_win(L"CreateFileW(read)");

  LARGE_INTEGER sz;
  if (!GetFileSizeEx(h, &sz))
    die_win(L"GetFileSizeEx");
  if (sz.QuadPart < 0 || (uint64_t)sz.QuadPart > SIZE_MAX - 1) {
    fwprintf(stderr, L"File too large.\n");
    ExitProcess(1);
  }

  size_t n = (size_t)sz.QuadPart;
  uint8_t *buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, n + 1);
  if (!buf) {
    fwprintf(stderr, L"OOM.\n");
    ExitProcess(1);
  }

  size_t off = 0;
  while (off < n) {
    DWORD chunk = 0;
    DWORD want =
        (DWORD)((n - off) > (size_t)0x7ffff000 ? 0x7ffff000 : (n - off));
    if (!ReadFile(h, buf + off, want, &chunk, NULL))
      die_win(L"ReadFile");
    if (chunk == 0)
      break;
    off += chunk;
  }
  CloseHandle(h);

  buf[off] = 0;    // NUL-terminate for string-y ops
  *out_size = off; // actual bytes read
  return buf;
}

static void write_entire_file(const wchar_t *path, const uint8_t *data,
                              size_t n) {
  HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE)
    die_win(L"CreateFileW(write)");

  size_t off = 0;
  while (off < n) {
    DWORD wrote = 0;
    DWORD want =
        (DWORD)((n - off) > (size_t)0x7ffff000 ? 0x7ffff000 : (n - off));
    if (!WriteFile(h, data + off, want, &wrote, NULL))
      die_win(L"WriteFile");
    off += wrote;
  }

  if (!FlushFileBuffers(h))
    die_win(L"FlushFileBuffers");
  CloseHandle(h);
}
static int checked_new_size(size_t in_n, size_t count, size_t nl, size_t rl,
                            size_t *out_new_n) {
  ptrdiff_t delta = (ptrdiff_t)rl - (ptrdiff_t)nl; // can be negative

  if (delta >= 0) {
    size_t add = (size_t)delta;
    if (count != 0 && add > (SIZE_MAX - in_n) / count)
      return 0; // overflow
    *out_new_n = in_n + count * add;
    return 1;
  } else {
    size_t sub = (size_t)(-delta);
    // new_n = in_n - count*sub, so require count*sub <= in_n and no overflow
    if (count != 0 && sub > in_n / count)
      return 0;
    *out_new_n = in_n - count * sub;
    return 1;
  }
}
static uint8_t *replace_all_ascii(const uint8_t *in, size_t in_n,
                                  const char *needle, const char *repl,
                                  size_t *out_n) {
  size_t nl = strlen(needle), rl = strlen(repl);
  if (nl == 0) {
    *out_n = in_n;
    return NULL;
  }

  // Count occurrences
  size_t count = 0;
  for (size_t i = 0; i + nl <= in_n;) {
    if (memcmp(in + i, needle, nl) == 0) {
      count++;
      i += nl;
    } else
      i++;
  }

  size_t new_n = 0;
  if (!checked_new_size(in_n, count, nl, rl, &new_n)) {
    fwprintf(stderr, L"Size overflow/underflow in replacement.\n");
    ExitProcess(1);
  }
  uint8_t *out = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, new_n + 1);
  if (!out) {
    fwprintf(stderr, L"OOM.\n");
    ExitProcess(1);
  }

  size_t oi = 0;
  for (size_t i = 0; i < in_n;) {
    if (i + nl <= in_n && memcmp(in + i, needle, nl) == 0) {
      memcpy(out + oi, repl, rl);
      oi += rl;
      i += nl;
    } else {
      out[oi++] = in[i++];
    }
  }
  out[oi] = 0;
  *out_n = oi;
  return out;
}

// Insert/delete in the middle (byte index == ASCII char index)
static uint8_t *splice_bytes(const uint8_t *in, size_t in_n, size_t index,
                             size_t delete_len, const uint8_t *insert,
                             size_t insert_len, size_t *out_n) {
  if (index > in_n)
    index = in_n;
  if (delete_len > in_n - index)
    delete_len = in_n - index;

  size_t new_n = in_n - delete_len + insert_len;
  uint8_t *out = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, new_n + 1);
  if (!out) {
    fwprintf(stderr, L"OOM.\n");
    ExitProcess(1);
  }

  memcpy(out, in, index);
  memcpy(out + index, insert, insert_len);
  memcpy(out + index + insert_len, in + index + delete_len,
         in_n - (index + delete_len));

  out[new_n] = 0;
  *out_n = new_n;
  return out;
}

static void make_tmp_path_same_dir(const wchar_t *orig, wchar_t *tmp,
                                   size_t tmp_cap) {
  // Simple: <orig>.tmp (later you can add PID/random to avoid collisions)
  _snwprintf_s(tmp, tmp_cap, _TRUNCATE, L"%s.tmp", orig);
}

int wmain(int argc, wchar_t **argv) {
  if (argc < 4) {
    fwprintf(stderr, L"Usage:\n  %s <file.c> <needle> <repl>\n", argv[0]);
    return 2;
  }

  const wchar_t *path = argv[1];
  char *needle = wide_to_ascii_dup(argv[2]);
  char *repl = wide_to_ascii_dup(argv[3]);

  size_t n = 0;
  uint8_t *buf = read_entire_file(path, &n);

  size_t out_n = 0;
  uint8_t *out = replace_all_ascii(buf, n, needle, repl, &out_n);
  if (!out) {
    out = buf;
    out_n = n;
  } // needle empty case

  wchar_t tmp[MAX_PATH];
  make_tmp_path_same_dir(path, tmp, MAX_PATH);

  write_entire_file(tmp, out, out_n);

  // Replace original with tmp (optional backup: set 3rd arg to L"<file>.bak")
  if (!ReplaceFileW(path, tmp, NULL, 0, NULL, NULL))
    die_win(L"ReplaceFileW");
  HeapFree(GetProcessHeap(), 0, needle);
  HeapFree(GetProcessHeap(), 0, repl);
  if (out != buf)
    HeapFree(GetProcessHeap(), 0, out);
  HeapFree(GetProcessHeap(), 0, buf);
  return 0;
}
