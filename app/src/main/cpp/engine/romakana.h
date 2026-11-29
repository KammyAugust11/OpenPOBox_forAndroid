typedef struct {
	unsigned char *roma;
	unsigned char *kana;
} RomaKana;

/* Longest input Roma2Kana converts; the caller's kana buffer
 * must hold 2 * ROMA2KANA_MAXLEN + 1 bytes (EUC-JP output). */
#define ROMA2KANA_MAXLEN 255

RomaKana *InitRomaTable();
int Roma2Kana(unsigned char *roma, unsigned char *kana, RomaKana *rktable);

#ifdef UNIX
#define StrLen strlen
#define StrCat strcat
#define StrNCompare strncmp
#define StrChr strchr
#define StrCopy strcpy
#define IsUpper isupper
#define ToLower tolower
#endif
