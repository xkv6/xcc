typedef int wchar_t;
typedef unsigned short char16_t;
typedef unsigned int char32_t;
wchar_t gw[] = L"h\u00e9llo";
char16_t g16[] = u"a\U0001F600b";
char32_t g32[] = U"x\U0001F600";
char g8[] = u8"é€";
const wchar_t *gp = L"ptr" L"cat" "plain";
long long chars(int i)
{
	switch (i) {
	case 0: return L'é';
	case 1: return u'€';
	case 2: return U'\U0001F600';
	case 3: return 'ab';
	case 4: return '\377';
	case 5: return L'\xffffffff';
	case 6: return sizeof(L"abc") * 100 + sizeof(u"abc") * 10 + sizeof(u8"é");
	case 7: return u8'a';
	default: return 'é' == 0;
	}
}
long long arrays(int i)
{
	wchar_t lw[] = L"wide";
	char16_t l16[8] = u"€!";
	return gw[i % 7] + g16[i % 5] * 3 + g32[i % 3] * 5 + g8[i % 6] * 7 + lw[i % 5] * 11 + l16[i % 8] * 13 + gp[i % 12];
}
