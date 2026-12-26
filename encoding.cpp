#include <windows.h>
#include <wchar.h>
#include <stdlib.h>
#include <string>

// 文字コード変換。
// COM (IMultiLanguage) は使わない。本体がメインスレッドを MTA で初期化していると
// CoInitialize が RPC_E_CHANGED_MODE で失敗し、変換が一切できなくなるため。

#define CP_FALLBACK 65001 // UTF-8

typedef HRESULT (WINAPI *ToUnicodeFunc)(LPDWORD, DWORD, LPCSTR, LPINT, LPWSTR, LPINT);
typedef HRESULT (WINAPI *FromUnicodeFunc)(LPDWORD, DWORD, LPCWSTR, LPINT, LPSTR, LPINT);

/**
 * OS の NLS で扱えないコードページ (UTF-16 / EUC-JP(51932) / ISO-2022-JP 等) 用の変換関数。
 * mlang.dll の通常の関数なので COM の初期化は不要。
 */
struct MLangFuncs {
	ToUnicodeFunc toUnicode;
	FromUnicodeFunc fromUnicode;
	MLangFuncs() : toUnicode(NULL), fromUnicode(NULL) {
		HMODULE dll = ::LoadLibraryW(L"mlang.dll");
		if (dll) {
			toUnicode   = (ToUnicodeFunc)::GetProcAddress(dll, "ConvertINetMultiByteToUnicode");
			fromUnicode = (FromUnicodeFunc)::GetProcAddress(dll, "ConvertINetUnicodeToMultiByte");
		}
	}
};

static const MLangFuncs &
getMLang()
{
	static MLangFuncs funcs;
	return funcs;
}

/**
 * レジストリの MIME データベースからエンコーディングコードを取得
 * @return エンコーディングコード。見つからなければ 0
 */
static int
findRegistryCharset(std::wstring name)
{
	// 別名 (AliasForCharset) をたどる。循環していても止まるよう回数を制限
	for (int i = 0; i < 4; i++) {
		if (name.empty() || name.find(L'\\') != std::wstring::npos) {
			break;
		}
		HKEY key;
		std::wstring path = L"MIME\\Database\\Charset\\" + name;
		if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
			break;
		}
		DWORD type = 0, code = 0, size = sizeof code;
		LONG ret = ::RegQueryValueExW(key, L"InternetEncoding", NULL, &type, (LPBYTE)&code, &size);
		if (ret == ERROR_SUCCESS && type == REG_DWORD) {
			::RegCloseKey(key);
			return (int)code;
		}
		wchar_t alias[128];
		size = sizeof alias - sizeof(wchar_t);
		ret = ::RegQueryValueExW(key, L"AliasForCharset", NULL, &type, (LPBYTE)alias, &size);
		::RegCloseKey(key);
		if (ret != ERROR_SUCCESS || type != REG_SZ) {
			break;
		}
		alias[size / sizeof(wchar_t)] = 0;
		name = alias;
	}
	return 0;
}

/**
 * IANA のエンコード名からエンコーディングコードを取得
 * @param encoding エンコード名
 * @return エンコーディングコード。不明な場合は UTF-8
 */
int
getEncoding(const wchar_t *encoding)
{
	if (!encoding) {
		return CP_FALLBACK;
	}
	std::wstring name(encoding);
	// charset="utf-8" のような引用符を取り除く
	if (name.size() >= 2 && (name[0] == L'"' || name[0] == L'\'') && name[name.size()-1] == name[0]) {
		name = name.substr(1, name.size() - 2);
	}
	if (name.empty()) {
		return CP_FALLBACK;
	}

	// よく使うものと、レジストリに登録が無い別名
	static const struct {
		const wchar_t *name;
		int code;
	} table[] = {
		{ L"utf-8",       65001 },
		{ L"utf8",        65001 },
		{ L"shift_jis",   932 },
		{ L"shift-jis",   932 },
		{ L"sjis",        932 },
		{ L"x-sjis",      932 },
		{ L"windows-31j", 932 },
		{ L"euc-jp",      51932 },
		{ L"iso-2022-jp", 50220 },
	};
	for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
		if (_wcsicmp(name.c_str(), table[i].name) == 0) {
			return table[i].code;
		}
	}

	int code = findRegistryCharset(name);
	if (code > 0) {
		return code;
	}

	// cp932 / windows-1252 のような番号つきの名前
	const wchar_t *num = NULL;
	if (_wcsnicmp(name.c_str(), L"cp", 2) == 0) {
		num = name.c_str() + 2;
	} else if (_wcsnicmp(name.c_str(), L"windows-", 8) == 0) {
		num = name.c_str() + 8;
	}
	if (num && *num >= L'0' && *num <= L'9') {
		wchar_t *end;
		long n = wcstol(num, &end, 10);
		if (*end == 0 && n > 0 && ::IsValidCodePage((UINT)n)) {
			return (int)n;
		}
	}
	return CP_FALLBACK;
}

/**
 * OS の変換関数 (NLS) を使うコードページかどうか。
 * ISO-2022-JP は NLS だと「～」「髙」などが別の文字になるため mlang.dll を使う。
 */
static bool
useNLS(int enc)
{
	return !(enc >= 50220 && enc <= 50222) && ::IsValidCodePage(enc);
}

/**
 * Unicode → マルチバイト
 * @param mb 出力先。NULL なら必要なサイズだけを調べる
 * @param mblen 出力先のサイズ
 * @return 出力サイズ。失敗したら 0
 */
static UINT
fromUnicode(int enc, const wchar_t *wc, UINT wclen, char *mb, UINT mblen)
{
	if (!wc || wclen == 0) {
		return 0;
	}
	if (useNLS(enc)) {
		return ::WideCharToMultiByte(enc, 0, wc, (int)wclen, mb, mb ? (int)mblen : 0, NULL, NULL);
	}
	FromUnicodeFunc func = getMLang().fromUnicode;
	if (func) {
		DWORD mode = 0;
		INT src = (INT)wclen;
		INT dst = mb ? (INT)mblen : 0;
		if (SUCCEEDED(func(&mode, enc, wc, &src, mb, &dst))) {
			return (UINT)dst;
		}
	}
	return 0;
}

/**
 * マルチバイト → Unicode
 * @param wc 出力先。NULL なら必要なサイズだけを調べる
 * @param wclen 出力先のサイズ (文字数)
 * @return 出力文字数。失敗したら 0
 */
static UINT
toUnicode(int enc, const char *mb, UINT mblen, wchar_t *wc, UINT wclen)
{
	if (!mb || mblen == 0) {
		return 0;
	}
	if (useNLS(enc)) {
		return ::MultiByteToWideChar(enc, 0, mb, (int)mblen, wc, wc ? (int)wclen : 0);
	}
	ToUnicodeFunc func = getMLang().toUnicode;
	if (func) {
		DWORD mode = 0;
		INT src = (INT)mblen;
		INT dst = wc ? (INT)wclen : 0;
		if (SUCCEEDED(func(&mode, enc, mb, &src, wc, &dst))) {
			return (UINT)dst;
		}
	}
	return 0;
}

UINT
getWCToMBLen(int enc, const wchar_t *wc, UINT wclen)
{
	return fromUnicode(enc, wc, wclen, NULL, 0);
}

void
convWCToMB(int enc, const wchar_t *wc, UINT *wclen, char *mb, UINT *mblen)
{
	*mblen = fromUnicode(enc, wc, *wclen, mb, *mblen);
}

UINT
getMBToWCLen(int enc, const char *mb, UINT mblen)
{
	return toUnicode(enc, mb, mblen, NULL, 0);
}

void
convMBToWC(int enc, const char *mb, UINT *mblen, wchar_t *wc, UINT *wclen)
{
	*wclen = toUnicode(enc, mb, *mblen, wc, *wclen);
}
