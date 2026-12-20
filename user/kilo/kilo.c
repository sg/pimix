// kilo, a small text editor by Salvatore Sanfilippo, as PicoCalc Lua changed it (marking, cut
// and paste, a search that shows its match, line numbers, and rows kept so that a large file
// fits a small heap). Here the parts that used PicoCalc Lua's keyboard, screen, card and Lua
// are replaced by the terminal and file calls that every Unix has, so it runs on any terminal
// that takes VT100 sequences. The licence is in the file LICENSE beside this one.

/*** includes ***/

#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/*** defines ***/

#define KILO_VERSION "0.2-Pimix"
#define KILO_TAB_STOP 2
#define KILO_QUIT_TIMES 3
#define KILO_ROW_STEP 256
#define KILO_SCRATCH_STEP 64
#define KILO_OUT_SIZE 512

#define STATUS_NOMEM   "\x1b[7;91m!! Out of memory !!\x1b[m Save (F1) and quit (F2)"

#define STATUS_DEFAULT "\x1b[7mF1\x1b[27m Save \x1b[7mF2\x1b[27m Quit \x1b[7mF3\x1b[27m Find \x1b[7mF4\x1b[27m Mark"
#define STATUS_MARK    "Mark Mode \x1b[7m^X\x1b[27m Cut \x1b[7m^C\x1b[27m Copy \x1b[7m^V\x1b[27m Paste \x1b[7mESC\x1b[27m Leave"
#define SAVE_SUFFIX ".~tmp"

enum editorKey {
	KEY_NULL = 0,       /* NULL */
	CTRL_C = 3,         /* Ctrl-c */
	CTRL_D = 4,         /* Ctrl-d */
	CTRL_F = 6,         /* Ctrl-f */
	CTRL_H = 8,         /* Ctrl-h */
	TAB = 9,            /* Tab */
	CTRL_L = 12,        /* Ctrl+l */
	ENTER = 13,         /* Enter */
	CTRL_Q = 17,        /* Ctrl-q */
	CTRL_S = 19,        /* Ctrl-s */
	CTRL_U = 21,        /* Ctrl-u */
	CTRL_V = 22,        /* Ctrl-v */
	CTRL_X = 23,        /* Ctrl-x */
	ESC = 27,           /* Escape */
	BACKSPACE =  127,   /* Backspace */

	ARROW_LEFT = 1000,
	ARROW_RIGHT,
	ARROW_UP,
	ARROW_DOWN,
	DEL_KEY,
	HOME_KEY,
	END_KEY,
	PAGE_UP,
	PAGE_DOWN,
	CTRL_TAB,
	SHIFT_ARROW_LEFT,
	SHIFT_ARROW_RIGHT,
	KEY_F1,
	KEY_F2,
	KEY_F3,
	KEY_F4,
};

enum editorHighlight {
	HL_NORMAL = 0,
	HL_COMMENT,
	HL_MLCOMMENT,
	HL_KEYWORD1,
	HL_KEYWORD2,
	HL_STRING,
	HL_NUMBER,
	HL_MATCH
};

enum editorMode {
	MODE_INSERT,
	MODE_MARK
};

#define HL_HIGHLIGHT_NUMBERS (1<<0)
#define HL_HIGHLIGHT_STRINGS (1<<1)

/*** data ***/

struct editorSyntax {
	char *filetype;
	char **filematch;
	char **keywords;
	char *singleline_comment_start;
	char *multiline_comment_start;
	char *multiline_comment_end;
	int flags;
};

// a row holds its text and nothing else, since three copies of every line did not fit a 40 KB file in the heap
typedef struct erow {
	char *chars;
	unsigned size : 31;
	unsigned hl_open_comment : 1;
} erow;

struct editorConfig {
	int cx, cy, want_rx;
	int markx, marky;
	int rx;
	int rowoff;
	int coloff;
	int screenrows;
	int screencols;
	int numrows;
	int rowcap;
	erow *row;
	char *render;
	unsigned char *hl;
	int rsize;
	int rcap;
	int match_row, match_rx, match_len;
	bool nomem;
	int numclipboard;
	erow *clipboard;
	int dirty;
	char *filename;
	char statusmsg[128];
	time_t statusmsg_time;
	struct editorSyntax *syntax;
	enum editorMode mode;
	bool redraw_rows;
	bool linenums;
};

struct editorConfig E;

static void *kilo_realloc(void *p, size_t size) {
	void *q = realloc(p, size);
	if (!q) E.nomem = true;
	return q;
}

/*** filetypes ***/

char *C_HL_extensions[] = { ".c", ".h", ".cpp", NULL };
char *C_HL_keywords[] = {
	"switch", "if", "while", "for", "break", "continue", "return", "else",
	"struct", "union", "typedef", "static", "enum", "class", "case",

	"int|", "long|", "double|", "float|", "char|", "unsigned|", "signed|",
	"void|", NULL
};

char *Lua_HL_extensions[] = { ".lua", NULL };
char *Lua_HL_keywords[] = {
	/* Keywords */
	"and","break","do","else","elseif","end",
	"false","for","function","goto","if","in",
	"local","nil","not","or","repeat","return",
	"then","true","until","while",

	/* Libs (ending with pipe) will be marked as HL_KEYWORD2 */
	"math|","table|","string|","term|","draw|","keys|","sys|","fs|",
	"colors|","sound|","wifi|","socket|",NULL
};

struct editorSyntax HLDB[] = {
	{
		"c",
		C_HL_extensions,
		C_HL_keywords,
		"//", "/*", "*/",
		HL_HIGHLIGHT_NUMBERS | HL_HIGHLIGHT_STRINGS
	},
	{
		"lua",
		Lua_HL_extensions,
		Lua_HL_keywords,
		"--", "--[[", "]]",
		HL_HIGHLIGHT_NUMBERS | HL_HIGHLIGHT_STRINGS
	},
};

#define HLDB_ENTRIES (sizeof(HLDB) / sizeof(HLDB[0]))

/*** prototypes ***/

void editorSetStatusMessage(const char *fmt, ...);
void editorRefreshScreen();
char *editorPrompt(char *prompt, void (*callback)(char *, int));
void editorEnterExitMark();

/*** terminal ***/

static struct termios orig_termios;
static bool raw;
static volatile sig_atomic_t resized;

static void disableRawMode(void) {
	if (raw) {
		raw = false;
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
	}
}

void die(const char *s) {
	write(STDOUT_FILENO, "\x1b[2J", 4);
	write(STDOUT_FILENO, "\x1b[H", 3);
	disableRawMode();

	perror(s);
	exit(1);
}

// tenths is how long a read waits for a byte before it gives up, and 0 has it wait for as long as it takes
static void setReadTimeout(int tenths) {
	struct termios t = orig_termios;
	cfmakeraw(&t);
	t.c_cc[VMIN] = tenths ? 0 : 1;
	t.c_cc[VTIME] = tenths;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == -1) die("tcsetattr");
}

static void enableRawMode(void) {
	if (tcgetattr(STDIN_FILENO, &orig_termios) == -1) die("tcgetattr");
	atexit(disableRawMode);
	raw = true;
	setReadTimeout(0);
}

static void onResize(int sig) {
	(void)sig;
	resized = 1;
}

// a terminal left as the editor has it would neither echo nor take whole lines
static void onEnd(int sig) {
	(void)sig;
	disableRawMode();
	_exit(1);
}

int getWindowSize(int *rows, int *cols) {
	struct winsize ws;
	// a terminal that does not give its size, as one on a serial line may not, is taken to have a VT100's
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0 || ws.ws_row == 0) {
		*rows = 24;
		*cols = 80;
	} else {
		*rows = ws.ws_row;
		*cols = ws.ws_col;
	}
	return 0;
}

static void editorResized(void) {
	resized = 0;
	getWindowSize(&E.screenrows, &E.screencols);
	E.screenrows -= 2;
	E.redraw_rows = true;
	editorRefreshScreen();
}

// one byte, or -1 if none came in the time the terminal has been set to wait
static int readByte(void) {
	unsigned char c;
	for (;;) {
		ssize_t n = read(STDIN_FILENO, &c, 1);
		if (n == 1) return c;
		if (n == 0) return -1;
		if (errno != EINTR) die("read");
		if (resized) editorResized();
	}
}

// what terminals send after an escape for the keys the editor takes: the Linux console's, a VT100's and xterm's
static const struct {
	const char *seq;
	int key;
} sequences[] = {
	{"[A", ARROW_UP}, {"[B", ARROW_DOWN}, {"[C", ARROW_RIGHT}, {"[D", ARROW_LEFT},
	{"OA", ARROW_UP}, {"OB", ARROW_DOWN}, {"OC", ARROW_RIGHT}, {"OD", ARROW_LEFT},
	{"[H", HOME_KEY}, {"[F", END_KEY}, {"OH", HOME_KEY}, {"OF", END_KEY},
	{"[1~", HOME_KEY}, {"[7~", HOME_KEY}, {"[4~", END_KEY}, {"[8~", END_KEY},
	{"[3~", DEL_KEY}, {"[5~", PAGE_UP}, {"[6~", PAGE_DOWN},
	{"[1;2C", SHIFT_ARROW_RIGHT}, {"[1;2D", SHIFT_ARROW_LEFT}, {"[Z", CTRL_TAB},
	{"[[A", KEY_F1}, {"[[B", KEY_F2}, {"[[C", KEY_F3}, {"[[D", KEY_F4},
	{"OP", KEY_F1}, {"OQ", KEY_F2}, {"OR", KEY_F3}, {"OS", KEY_F4},
	{"[11~", KEY_F1}, {"[12~", KEY_F2}, {"[13~", KEY_F3}, {"[14~", KEY_F4},
};

// The key whose sequence an escape began, ESC if nothing followed, which is the Esc key
// itself, or KEY_NULL for a sequence that is no key the editor takes.
static int readSequence(void) {
	char seq[8];
	int len = 0;
	int key = KEY_NULL;

	// the bytes of a sequence come together, so a short wait tells them from a key typed after Esc
	setReadTimeout(1);
	int c = readByte();
	if (c == -1) {
		key = ESC;
	} else if (c == '[' || c == 'O') {
		seq[len++] = c;
		while (len < (int)sizeof(seq) - 1 && (c = readByte()) != -1) {
			seq[len++] = c;
			// a letter or a tilde ends one, except the second bracket of the Linux console's function keys
			if (c >= '@' && !(len == 2 && c == '[')) break;
			if (seq[0] == 'O') break;
		}
		seq[len] = '\0';
		for (unsigned int i = 0; i < sizeof(sequences) / sizeof(sequences[0]); i++)
			if (!strcmp(seq, sequences[i].seq)) key = sequences[i].key;
	}
	setReadTimeout(0);
	return key;
}

int editorReadKey() {
	while(true) { // if we didn't return anything useful, do again
		int c = readByte();

		if (c == ESC) c = readSequence();
		switch(c) {
			case KEY_NULL:
				break;
			case CTRL_C:
			case CTRL_D:
			case CTRL_F:
			case CTRL_H:
			case TAB:
			case CTRL_L:
			case ENTER:
			case CTRL_Q:
			case CTRL_S:
			case CTRL_U:
			case CTRL_V:
			case CTRL_X:
			case ESC:
			case BACKSPACE:
				return c;
			// a terminal set to send a line feed for its Enter key
			case '\n':
				return ENTER;
			default:
				if (c >= ARROW_LEFT || isprint(c))
					return c;
		}
	}
	return KEY_NULL; // shouldn't reach
}

/*** syntax highlighting ***/

int is_separator(int c) {
	return isspace(c) || c == '\0' || strchr(",.()+-/*=~%<>[];", c) != NULL;
}

// with no room to grow, the length already held is given and the row is shown cut short
static int editorScratch(int need) {
	if (need > E.rcap) {
		int cap = (need + KILO_SCRATCH_STEP - 1) / KILO_SCRATCH_STEP * KILO_SCRATCH_STEP;
		char *render = kilo_realloc(E.render, cap + 1);
		if (render) E.render = render;
		unsigned char *hl = render ? kilo_realloc(E.hl, cap) : NULL;
		if (hl) {
			E.hl = hl;
			E.rcap = cap;
		}
	}
	return need < E.rcap ? need : E.rcap;
}

void editorRenderRow(erow *row) {
	int tabs = 0;
	int j;
	for (j = 0; j < row->size; j++)
		if (row->chars[j] == '\t') tabs++;

	int cap = editorScratch(row->size + tabs*(KILO_TAB_STOP - 1));

	int idx = 0;
	for (j = 0; j < row->size && idx < cap; j++) {
		if (row->chars[j] == '\t') {
			E.render[idx++] = ' ';
			while (idx % KILO_TAB_STOP != 0 && idx < cap) E.render[idx++] = ' ';
		} else {
			E.render[idx++] = row->chars[j];
		}
	}
	E.render[idx] = '\0';
	E.rsize = idx;
}

int editorHighlight(int in_comment) {
	memset(E.hl, HL_NORMAL, E.rsize);

	if (E.syntax == NULL) return 0;

	char **keywords = E.syntax->keywords;

	char *scs = E.syntax->singleline_comment_start;
	char *mcs = E.syntax->multiline_comment_start;
	char *mce = E.syntax->multiline_comment_end;

	int scs_len = scs ? strlen(scs) : 0;
	int mcs_len = mcs ? strlen(mcs) : 0;
	int mce_len = mce ? strlen(mce) : 0;

	int prev_sep = 1;
	int in_string = 0;

	int i = 0;
	while (i < E.rsize) {
		char c = E.render[i];
		unsigned char prev_hl = (i > 0) ? E.hl[i - 1] : HL_NORMAL;

		if (mcs_len && mce_len && !in_string) {
			if (in_comment) {
				E.hl[i] = HL_MLCOMMENT;
				if (!strncmp(&E.render[i], mce, mce_len)) {
					memset(&E.hl[i], HL_MLCOMMENT, mce_len);
					i += mce_len;
					in_comment = 0;
					prev_sep = 1;
					continue;
				} else {
					i++;
					continue;
				}
			} else if (!strncmp(&E.render[i], mcs, mcs_len)) {
				memset(&E.hl[i], HL_MLCOMMENT, mcs_len);
				i += mcs_len;
				in_comment = 1;
				continue;
			}
		}

		if (scs_len && !in_string && !in_comment) {
			if (!strncmp(&E.render[i], scs, scs_len)) {
				memset(&E.hl[i], HL_COMMENT, E.rsize - i);
				break;
			}
		}

		if (E.syntax->flags & HL_HIGHLIGHT_STRINGS) {
			if (in_string) {
				E.hl[i] = HL_STRING;
				if (c == '\\' && i + 1 < E.rsize) {
					E.hl[i + 1] = HL_STRING;
					i += 2;
					continue;
				}
				if (c == in_string) in_string = 0;
				i++;
				prev_sep = 1;
				continue;
			} else {
				if (c == '"' || c == '\'') {
					in_string = c;
					E.hl[i] = HL_STRING;
					i++;
					continue;
				}
			}
		}

		if (E.syntax->flags & HL_HIGHLIGHT_NUMBERS) {
			if ((isdigit(c) && (prev_sep || prev_hl == HL_NUMBER)) ||
					(c == '.' && prev_hl == HL_NUMBER)) {
				E.hl[i] = HL_NUMBER;
				i++;
				prev_sep = 0;
				continue;
			}
		}

		if (prev_sep) {
			int j;
			for (j = 0; keywords[j]; j++) {
				int klen = strlen(keywords[j]);
				int kw2 = keywords[j][klen - 1] == '|';
				if (kw2) klen--;

				if (!strncmp(&E.render[i], keywords[j], klen) &&
						is_separator(E.render[i + klen])) {
					memset(&E.hl[i], kw2 ? HL_KEYWORD2 : HL_KEYWORD1, klen);
					i += klen;
					break;
				}
			}
			if (keywords[j] != NULL) {
				prev_sep = 0;
				continue;
			}
		}

		prev_sep = is_separator(c);
		i++;
	}

	return in_comment;
}

void editorRenderRowAt(int at) {
	editorRenderRow(&E.row[at]);
	editorHighlight(at > 0 && E.row[at - 1].hl_open_comment);
}

// a loop and not a call per row, because a comment opened at the top of a long file changes every row below it
void editorUpdateSyntax(int at) {
	for (; at < E.numrows; at++) {
		int open = 0;
		if (E.syntax) {
			editorRenderRow(&E.row[at]);
			open = editorHighlight(at > 0 && E.row[at - 1].hl_open_comment);
		}
		if (open == E.row[at].hl_open_comment) break;
		E.row[at].hl_open_comment = open;
	}
}

void editorUpdateSyntaxAll() {
	int open = 0;
	for (int at = 0; at < E.numrows; at++) {
		if (E.syntax) {
			editorRenderRow(&E.row[at]);
			open = editorHighlight(open);
		}
		E.row[at].hl_open_comment = open;
	}
}

int editorSyntaxToColor(int hl) {
	switch (hl) {
		case HL_COMMENT:
		case HL_MLCOMMENT: return 36;
		case HL_KEYWORD1: return 93;
		case HL_KEYWORD2: return 92;
		case HL_STRING: return 95;
		case HL_NUMBER: return 91;
		case HL_MATCH: return 94;
		default: return 37;
	}
}

void editorSelectSyntaxHighlight() {
	E.syntax = NULL;
	if (E.filename == NULL) return;

	char *ext = strrchr(E.filename, '.');

	for (unsigned int j = 0; j < HLDB_ENTRIES; j++) {
		struct editorSyntax *s = &HLDB[j];
		unsigned int i = 0;
		while (s->filematch[i]) {
			int is_ext = (s->filematch[i][0] == '.');
			if ((is_ext && ext && !strcmp(ext, s->filematch[i])) ||
					(!is_ext && strstr(E.filename, s->filematch[i]))) {
				E.syntax = s;
				editorUpdateSyntaxAll();
				return;
			}
			i++;
		}
	}
}

/*** row operations ***/

int editorRowCxToRx(erow *row, int cx) {
	int rx = 0;
	int j;
	for (j = 0; j < cx; j++) {
		if (row->chars[j] == '\t')
			rx += (KILO_TAB_STOP - 1) - (rx % KILO_TAB_STOP);
		rx++;
	}
	return rx;
}

int editorRowRxToCx(erow *row, int rx) {
	int cur_rx = 0;
	int cx;
	for (cx = 0; cx < row->size; cx++) {
		if (row->chars[cx] == '\t')
			cur_rx += (KILO_TAB_STOP - 1) - (cur_rx % KILO_TAB_STOP);
		cur_rx++;

		if (cur_rx > rx) return cx;
	}
	return cx;
}

bool editorInsertRow(int at, char *s, size_t len) {
	if (at < 0 || at > E.numrows) return false;

	char *chars = kilo_realloc(NULL, len + 1);
	if (!chars) return false;

	// grown in steps, as growing by a row moves the whole table for every line of a file
	if (E.numrows == E.rowcap) {
		erow *rows = kilo_realloc(E.row, sizeof(erow) * (E.rowcap + KILO_ROW_STEP));
		if (!rows) {
			free(chars);
			return false;
		}
		E.row = rows;
		E.rowcap += KILO_ROW_STEP;
	}
	memmove(&E.row[at + 1], &E.row[at], sizeof(erow) * (E.numrows - at));

	memcpy(chars, s, len);
	chars[len] = '\0';
	E.row[at].chars = chars;
	E.row[at].size = len;
	// what the row below was coloured against, so that it is redone only if this row changes it
	E.row[at].hl_open_comment = (at > 0 && E.row[at - 1].hl_open_comment);

	E.numrows++;
	editorUpdateSyntax(at);
	E.dirty++;
	return true;
}

void editorDelRow(int at) {
	if (at < 0 || at >= E.numrows) return;
	free(E.row[at].chars);
	memmove(&E.row[at], &E.row[at + 1], sizeof(erow) * (E.numrows - at - 1));
	E.numrows--;
	editorUpdateSyntax(at);
	E.dirty++;
}

bool editorRowInsertString(erow *row, int at, char *s, size_t len) {
	if (len < 1) return true;
	if (at < 0 || at > row->size) at = row->size;
	char *chars = kilo_realloc(row->chars, row->size + len + 1);
	if (!chars) return false;
	row->chars = chars;
	memmove(&row->chars[at + len], &row->chars[at], row->size - at + 1);
	memcpy(&row->chars[at], s, len);
	row->size += len;
	row->chars[row->size] = '\0';
	editorUpdateSyntax(row - E.row);
	E.dirty++;
	return true;
}

bool editorRowInsertChar(erow *row, int at, int c) {
	if (at < 0 || at > row->size) at = row->size;
	char *chars = kilo_realloc(row->chars, row->size + 2);
	if (!chars) return false;
	row->chars = chars;
	memmove(&row->chars[at + 1], &row->chars[at], row->size - at + 1);
	row->size++;
	row->chars[at] = c;
	editorUpdateSyntax(row - E.row);
	E.dirty++;
	return true;
}

bool editorRowAppendString(erow *row, char *s, size_t len) {
	return editorRowInsertString(row, row->size, s, len);
}

void editorRowDelChar(erow *row, int at) {
	if (at < 0 || at >= row->size) return;
	memmove(&row->chars[at], &row->chars[at + 1], row->size - at);
	row->size--;
	editorUpdateSyntax(row - E.row);
	E.dirty++;
}

bool editorCopyRow(erow* source, int idx, int at, int len) {
	erow* dest = &E.clipboard[idx];
	dest->chars = kilo_realloc(NULL, len + 1);
	if (!dest->chars) return false;
	dest->size = len;
	memcpy(dest->chars, &source->chars[at], len);
	dest->chars[len] = '\0';
	dest->hl_open_comment = 0;
	return true;
}

void editorFreeClipboard() {
	for (int i = 0; i < E.numclipboard; ++i) free(E.clipboard[i].chars);
	free(E.clipboard);
	E.clipboard = NULL;
	E.numclipboard = 0;
}

/*** editor operations ***/

void editorOrderMarkPos(int* m1x, int* m1y, int* m2x, int* m2y) {
	if (E.mode == MODE_MARK) {
		if (E.cy < E.marky || (E.cx < E.markx && E.cy == E.marky)) {
			*m1x = E.cx;
			*m1y = E.cy;
			*m2x = E.markx;
			*m2y = E.marky;
		} else {
			*m1x = E.markx;
			*m1y = E.marky;
			*m2x = E.cx;
			*m2y = E.cy;
		}
		// the cursor can stand on the line after the last, which has no row
		if (*m2y >= E.numrows && E.numrows > 0) {
			*m2y = E.numrows - 1;
			*m2x = E.row[*m2y].size;
		}
	}
}

void editorInsertChar(int c) {
	if (E.cy == E.numrows) {
		if (!editorInsertRow(E.numrows, "", 0)) return;
	}
	if (!editorRowInsertChar(&E.row[E.cy], E.cx, c)) return;
	E.cx++;
	E.redraw_rows = true;
}

bool editorInsertNewline(bool tabs) {
	int new_x = 0;
	if (E.cx == 0) {
		if (!editorInsertRow(E.cy, "", 0)) return false;
	} else {
		erow *row = &E.row[E.cy];
		// count tab indentation in current row
		int num_tabs = 0;
		while (*&row->chars[num_tabs] == '\t') num_tabs++;
		if (!editorInsertRow(E.cy + 1, &row->chars[E.cx], row->size - E.cx)) return false;
		// add tabs to new row
		if (tabs) {
			while (new_x < num_tabs && editorRowInsertChar(&E.row[E.cy+1], 0, '\t')) new_x++;
		}
		row = &E.row[E.cy];
		row->size = E.cx;
		row->chars[row->size] = '\0';
		editorUpdateSyntax(E.cy);
	}
	E.cy++;
	E.cx = new_x;
	E.redraw_rows = true;
	return true;
}

void editorInsertClipboard() {
	if (E.numclipboard < 1) return;

	for (int y = 0; y < E.numclipboard; y++) {
		if (y > 0 && !editorInsertNewline(false)) break;
		if (E.cy == E.numrows && !editorInsertRow(E.numrows, "", 0)) break;
		if (!editorRowInsertString(&E.row[E.cy], E.cx, E.clipboard[y].chars, E.clipboard[y].size)) break;
		E.cx += E.clipboard[y].size;
	}

	E.redraw_rows = true;
}

bool editorCopyMark() {
	if (E.mode != MODE_MARK) return false;
	if (E.cy == E.marky && E.cx == E.markx) return false; // make sure mark is not empty

	int m1x, m1y, m2x, m2y;
	editorOrderMarkPos(&m1x, &m1y, &m2x, &m2y);

	editorFreeClipboard();

	E.clipboard = kilo_realloc(NULL, sizeof(erow) * (m2y - m1y + 1));
	if (!E.clipboard) return false;

	for (int y = m1y; y <= m2y; y++) {
		int from = (y == m1y) ? m1x : 0;
		int to = (y == m2y) ? m2x : (int)E.row[y].size;
		if (!editorCopyRow(&E.row[y], y - m1y, from, to - from)) {
			editorFreeClipboard();
			return false;
		}
		E.numclipboard++;
	}
	return true;
}

void editorDelChar() {
	if (E.cy == E.numrows) return;
	if (E.cx == 0 && E.cy == 0) return;

	erow *row = &E.row[E.cy];
	if (E.cx > 0) {
		editorRowDelChar(row, E.cx - 1);
		E.cx--;
	} else {
		int cx = E.row[E.cy - 1].size;
		if (!editorRowAppendString(&E.row[E.cy - 1], row->chars, row->size)) return;
		E.cx = cx;
		editorDelRow(E.cy);
		E.cy--;
	}

	E.want_rx = editorRowCxToRx(&E.row[E.cy], E.cx);
	E.redraw_rows = true;
}

void editorDelMark() {
	if (E.mode != MODE_MARK) return;
	if (E.cy == E.marky && E.cx == E.markx) return; // make sure mark is not empty

	int m1x, m1y, m2x, m2y, tail_len, y;

	editorOrderMarkPos(&m1x, &m1y, &m2x, &m2y);

	// pick up what's right of mark
	tail_len = E.row[m2y].size - m2x;

	if (m2y == m1y) { // selection is in the same row
		// put it in what's left of mark
		memmove(&E.row[m1y].chars[m1x], &E.row[m2y].chars[m2x], tail_len);
		E.row[m1y].size -= m2x - m1x;
		E.row[m1y].chars[E.row[m1y].size] = '\0';
		editorUpdateSyntax(m1y);
		E.dirty++;
	} else { // multiple rows
		// nothing is cut until the joined row has its room, so a failure leaves the text whole
		char *chars = kilo_realloc(E.row[m1y].chars, m1x + tail_len + 1);
		if (!chars) return;
		memcpy(&chars[m1x], &E.row[m2y].chars[m2x], tail_len);
		chars[m1x + tail_len] = '\0';
		E.row[m1y].chars = chars;
		E.row[m1y].size = m1x + tail_len;
		editorUpdateSyntax(m1y);

		// delete everything that was inbetween
		for (y = 0; y < m2y - m1y; y++) {
			editorDelRow(m1y + 1);
		}
	}

	E.cx = m1x;
	E.cy = m1y;
	E.want_rx = editorRowCxToRx(&E.row[E.cy], E.cx);

	editorEnterExitMark();
}

void editorIndentMark(int tab) {
	int m1x, m1y, m2x, m2y, y;
	editorOrderMarkPos(&m1x, &m1y, &m2x, &m2y);

	for (y = m1y; y <= m2y && y < E.numrows; y++) {
		if (tab == TAB) {
			if (!editorRowInsertChar(&E.row[y], 0, '\t')) break;
			if (y == E.cy) E.cx++;
			if (y == E.marky) E.markx++;
		} else if (tab == CTRL_TAB) {
			if (E.row[y].chars[0] == '\t') {
				if (y == E.cy && E.cx > 0) E.cx--;
				if (y == E.marky && E.markx > 0) E.markx--;
				editorRowDelChar(&E.row[y], 0);
			}
		}
	}

	E.redraw_rows = true;
}

/*** file i/o ***/

const char *editorOpen(const char *filename) {
	E.dirty = 0;
	free(E.filename);
	size_t fnlen = strlen(filename)+1;
	E.filename = kilo_realloc(NULL, fnlen);
	if (!E.filename) return "not enough memory";
	memcpy(E.filename,filename,fnlen);

	editorSelectSyntaxHighlight();

	FILE *fp = fopen(filename, "r");
	// if it doesn't exist we're just starting a new file
	if (!fp) return errno == ENOENT ? NULL : strerror(errno);

	char *line = NULL;
	size_t cap = 0;
	ssize_t len;
	bool stored = true;
	errno = 0;
	while (stored && (len = getline(&line, &cap, fp)) != -1) {
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
		// a file cut short here would replace the whole one at the next save
		stored = editorInsertRow(E.numrows, line, len) && !E.nomem;
	}
	int err = feof(fp) ? 0 : errno;
	free(line);
	fclose(fp);
	E.dirty = 0;
	if (!stored || E.nomem || err == ENOMEM) return "not enough memory";
	if (err) return strerror(err);
	return NULL;
}

void editorSave(void) {
	if (E.filename == NULL) {
		E.filename = editorPrompt("Save as: %s (ESC to cancel)", NULL);
		if (E.filename == NULL) {
			editorSetStatusMessage("Save aborted");
			return;
		}
		editorSelectSyntaxHighlight();
	}
	const char *filename = E.filename;

	// written beside the file and renamed over it, so that a save that fails partway leaves the old file whole
	char beside[PATH_MAX];
	if (snprintf(beside, sizeof(beside), "%s" SAVE_SUFFIX, filename) >= (int)sizeof(beside)) {
		editorSetStatusMessage("Can't save! %s", strerror(ENAMETOOLONG));
		return;
	}

	// the file keeps the permissions it has, which a script that can be run would otherwise lose
	struct stat st;
	mode_t mode = stat(filename, &st) == 0 ? (st.st_mode & 07777) : 0666;

	int fd = open(beside, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd == -1) {
		editorSetStatusMessage("Can't save! %s", strerror(errno));
		return;
	}

	int err = 0;
	for (int j = 0; j < E.numrows && !err; j++) {
		erow *row = &E.row[j];
		size_t size = row->size + 1, done = 0;
		// the newline goes out in place of the terminator, as one buffer of the whole file may not be had
		row->chars[row->size] = '\n';
		while (done < size && !err) {
			ssize_t n = write(fd, row->chars + done, size - done);
			if (n > 0) done += n;
			else if (n == 0) err = ENOSPC;
			else if (errno != EINTR) err = errno;
		}
		row->chars[row->size] = '\0';
	}
	if (close(fd) == -1 && !err) err = errno;
	if (!err && rename(beside, filename) == -1) err = errno;
	if (err) {
		unlink(beside);
		editorSetStatusMessage("Can't save! %s", strerror(err));
		return;
	}
	E.dirty = 0;
}

/*** find ***/

void editorFindCallback(char *query, int key) {
	static int last_match = -1;
	static int direction = 1;

	E.match_row = -1;

	if (key == '\r' || key == '\x1b') {
		last_match = -1;
		direction = 1;
		return;
	} else if (key == ARROW_RIGHT || key == ARROW_DOWN) {
		direction = 1;
	} else if (key == ARROW_LEFT || key == ARROW_UP) {
		direction = -1;
	} else {
		last_match = -1;
		direction = 1;
	}

	if (last_match == -1) direction = 1;
	int current = last_match;
	int i;
	for (i = 0; i < E.numrows; i++) {
		current += direction;
		if (current == -1) current = E.numrows - 1;
		else if (current == E.numrows) current = 0;

		erow *row = &E.row[current];
		editorRenderRow(row);
		char *match = strstr(E.render, query);
		if (match) {
			last_match = current;
			E.cy = current;
			E.cx = editorRowRxToCx(row, match - E.render);
			E.rowoff = E.numrows;

			E.match_row = current;
			E.match_rx = match - E.render;
			E.match_len = strlen(query);
			break;
		}
	}
	E.redraw_rows = true;
}

void editorFind() {
	int saved_cx = E.cx;
	int saved_cy = E.cy;
	int saved_coloff = E.coloff;
	int saved_rowoff = E.rowoff;

	char *query = editorPrompt("Search: %s (Use ESC/Arrows/Enter)",
														 editorFindCallback);

	if (query) {
		free(query);
	} else {
		E.cx = saved_cx;
		E.cy = saved_cy;
		E.coloff = saved_coloff;
		E.rowoff = saved_rowoff;
	}
	E.redraw_rows = true;
}

/*** append buffer ***/

// a fixed size sent on as it fills, so that the screen can still be drawn when the heap is spent
struct abuf {
	int len;
	char b[KILO_OUT_SIZE];
};

void abFlush(struct abuf *ab) {
	if (ab->len) write(STDOUT_FILENO, ab->b, ab->len);
	ab->len = 0;
}

void abAppend(struct abuf *ab, const char *s, int len) {
	while (len > 0) {
		if (ab->len == KILO_OUT_SIZE) abFlush(ab);
		int n = KILO_OUT_SIZE - ab->len;
		if (n > len) n = len;
		memcpy(&ab->b[ab->len], s, n);
		ab->len += n;
		s += n;
		len -= n;
	}
}

/*** output ***/

int editorScroll() {
	int old_rowoff = E.rowoff;
	int old_coloff = E.coloff;

	E.rx = 0;
	if (E.cy < E.numrows) {
		E.rx = editorRowCxToRx(&E.row[E.cy], E.cx);
	}

	if (E.cy < E.rowoff) {
		E.rowoff = E.cy;
	}
	if (E.cy >= E.rowoff + E.screenrows) {
		E.rowoff = E.cy - E.screenrows + 1;
	}

	// line number margin, measures longest number width possible on screen
	int margin = 0;
	int longest = (E.screenrows + E.rowoff > E.numrows ? E.numrows : E.screenrows + E.rowoff);
	if (E.linenums) margin = snprintf(NULL, 0, "%d", longest) + 1;
	int screencols = E.screencols - margin;

	if (E.rx < E.coloff) {
		E.coloff = E.rx;
	}
	if (E.rx >= E.coloff + screencols) {
		E.coloff = E.rx - screencols + 1;
	}

	if (E.rowoff != old_rowoff || E.coloff != old_coloff) E.redraw_rows = true;

	return margin;
}

void editorDrawRows(struct abuf *ab, int margin) {
	int y;
	int m1x, m1y, m2x, m2y, rowmx, in_mark = 0;
	editorOrderMarkPos(&m1x, &m1y, &m2x, &m2y);

	// shorten screencols by margin
	int screencols = E.screencols - margin;

	for (y = 0; y < E.screenrows; y++) {
		if (E.redraw_rows) {
			int filerow = y + E.rowoff;
			if (filerow >= E.numrows) {
				int padding = margin;
				while (padding--) abAppend(ab, " ", 1);
				if (E.numrows == 0 && y == E.screenrows / 3) {
					char welcome[80];
					int welcomelen = snprintf(welcome, sizeof(welcome),
						"Kilo editor -- version %s", KILO_VERSION);
					if (welcomelen > screencols) welcomelen = screencols;
					padding = (screencols - welcomelen) / 2;
					if (padding) {
						abAppend(ab, "~", 1);
						padding--;
					}
					while (padding--) abAppend(ab, " ", 1);
					abAppend(ab, welcome, welcomelen);
				} else {
					abAppend(ab, "~", 1);
				}
			} else {
				editorRenderRowAt(filerow);
				if (filerow == E.match_row) {
					for (int k = E.match_rx; k < E.match_rx + E.match_len && k < E.rsize; k++) E.hl[k] = HL_MATCH;
				}
				int len = E.rsize - E.coloff;
				if (len < 0) len = 0;
				if (len > screencols) len = screencols;
				char *c = &E.render[E.coloff];
				unsigned char *hl = &E.hl[E.coloff];
				int current_color = -1;
				int j;
				if (E.linenums) {
					char linenumbuf[32];
					int linenumlen = snprintf(linenumbuf, sizeof(linenumbuf), "\x1b[90m%*d \x1b[39m", margin-1, filerow+1);
					abAppend(ab, linenumbuf, linenumlen);
				}
				if (E.mode == MODE_MARK) {
					if (m1y < filerow && m2y > filerow) in_mark = 1;
					if (in_mark == 1) abAppend(ab, "\x1b[7m", 4);
				}
				for (j = 0; j < len; j++) {
					if (E.mode == MODE_MARK) {
						if (in_mark == 0 && filerow == m1y) {
							rowmx = editorRowCxToRx(&E.row[filerow], m1x);
							if (rowmx <= j + E.coloff) {
								in_mark = 1;
								abAppend(ab, "\x1b[7m", 4);
							}
						}
						if (in_mark == 1 && filerow == m2y) {
							rowmx = editorRowCxToRx(&E.row[filerow], m2x);
							if (rowmx <= j + E.coloff) {
								in_mark = 0;
								abAppend(ab, "\x1b[27m", 5);
							}
						}
					}
					if (iscntrl(c[j])) {
						char sym = (c[j] <= 26) ? '@' + c[j] : '?';
						abAppend(ab, "\x1b[7m", 4);
						abAppend(ab, &sym, 1);
						abAppend(ab, "\x1b[m", 3);
						if (current_color != -1) {
							char buf[16];
							int clen = snprintf(buf, sizeof(buf), "\x1b[%dm", current_color);
							abAppend(ab, buf, clen);
						}
					} else if (hl[j] == HL_NORMAL) {
						if (current_color != -1) {
							abAppend(ab, "\x1b[39m", 5);
							current_color = -1;
						}
						abAppend(ab, &c[j], 1);
					} else {
						int color = editorSyntaxToColor(hl[j]);
						if (color != current_color) {
							current_color = color;
							char buf[16];
							int clen = snprintf(buf, sizeof(buf), "\x1b[%dm", color);
							abAppend(ab, buf, clen);
						}
						abAppend(ab, &c[j], 1);
					}
				}
				if (E.mode == MODE_MARK) {
					// edge case: mark starts at end of line
					if (in_mark == 0 && filerow == m1y) {
						rowmx = editorRowCxToRx(&E.row[filerow], m1x);
						if (rowmx >= len) in_mark = 1;
					}
					// edge case: mark ends at end of line
					if (in_mark == 1 && filerow == m2y) {
						rowmx = editorRowCxToRx(&E.row[filerow], m2x);
						if (rowmx >= len) {
							in_mark = 0;
							abAppend(ab, "\x1b[27m", 5);
						}
					}
				}
				abAppend(ab, "\x1b[39m", 5);
			}
			abAppend(ab, "\x1b[K", 3);
		}
		abAppend(ab, "\r\n", 2);
	}
	E.redraw_rows = false;
}

int strlenWithoutANSI(char* msg, int* real_len) {
	bool in_escape = 0;
	int count = 0;
	if (real_len) (*real_len) = 0;
	while (*msg && count < E.screencols) {
		if (*msg == '\x1b') in_escape = true;
		if (!in_escape) count++;
		if (in_escape && *msg == 'm') in_escape = false;
		msg++;
		if (real_len) (*real_len)++;
	}
	return count;
}

// the charge of the PicoCalc's battery in percent, or -1 on a machine that has none to ask
static int batteryPercent(void) {
	static time_t asked;
	static int percent = -1;
	time_t now = time(NULL);

	// the answer comes from the keyboard's controller, which is too slow to ask at every key
	if (!asked || now - asked >= 10) {
		char text[16];
		int fd = open("/dev/battery", O_RDONLY);
		ssize_t n = fd == -1 ? -1 : read(fd, text, sizeof(text) - 1);
		if (fd != -1) close(fd);
		percent = -1;
		if (n > 0) {
			text[n] = '\0';
			percent = atoi(text);
		}
		asked = now ? now : 1;
	}
	return percent;
}

void editorDrawStatusBar(struct abuf *ab) {
	abAppend(ab, "\x1b[7m", 4);
	char status[80], rstatus[80];
	int len = snprintf(status, sizeof(status), "%.20s %s",
		E.filename ? E.filename : "[No Name]",
		E.dirty ? "(modified)" : "");
	int battery = batteryPercent();
	int rlen = snprintf(rstatus, sizeof(rstatus), "%d/%d", E.cy + 1, E.numrows);
	if (battery >= 0) rlen += snprintf(rstatus + rlen, sizeof(rstatus) - rlen, " \x1b[92m %d%%", battery);
	int rlen_ansi = strlenWithoutANSI(rstatus, NULL);
	if (len > E.screencols) len = E.screencols;
	abAppend(ab, status, len);
	while (len < E.screencols) {
		if (E.screencols - len == rlen_ansi) {
			abAppend(ab, rstatus, rlen);
			break;
		} else {
			abAppend(ab, " ", 1);
			len++;
		}
	}
	abAppend(ab, "\x1b[m", 3);
	abAppend(ab, "\r\n", 2);
}

void editorDrawMessageBar(struct abuf *ab) {
	if (time(NULL) - E.statusmsg_time > 5)
		editorSetStatusMessage(STATUS_DEFAULT);
	abAppend(ab, "\x1b[K", 3);
	int msglen = 0;
	strlenWithoutANSI(E.statusmsg, &msglen);
	abAppend(ab, E.statusmsg, msglen);
}

void editorRefreshScreen() {
	int margin = editorScroll();

	// permanent statuses
	if (E.mode == MODE_MARK) editorSetStatusMessage(STATUS_MARK);

	struct abuf ab;
	ab.len = 0;

	abAppend(&ab, "\x1b[m", 3);
	abAppend(&ab, "\x1b[?25l", 6);
	abAppend(&ab, "\x1b[H", 3);

	editorDrawRows(&ab, margin);
	editorDrawStatusBar(&ab);
	editorDrawMessageBar(&ab);

	char buf[32];
	snprintf(buf, sizeof(buf), "\x1b[%d;%dH", (E.cy - E.rowoff) + 1,
																						(E.rx - E.coloff) + 1 + margin);
	abAppend(&ab, buf, strlen(buf));

	abAppend(&ab, "\x1b[?25h", 6);

	abFlush(&ab);
}

void editorSetStatusMessage(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(E.statusmsg, sizeof(E.statusmsg), fmt, ap);
	va_end(ap);
	E.statusmsg_time = time(NULL);
}

/*** input ***/

char *editorPrompt(char *prompt, void (*callback)(char *, int)) {
	size_t bufsize = 128;
	char *buf = kilo_realloc(NULL, bufsize);
	if (!buf) return NULL;

	size_t buflen = 0;
	buf[0] = '\0';

	while (1) {
		editorSetStatusMessage(prompt, buf);
		editorRefreshScreen();

		int c = editorReadKey();
		if (c == DEL_KEY || c == CTRL_H || c == BACKSPACE) {
			if (buflen != 0) buf[--buflen] = '\0';
		} else if (c == '\x1b') {
			editorSetStatusMessage(STATUS_DEFAULT);
			if (callback) callback(buf, c);
			free(buf);
			return NULL;
		} else if (c == '\r') {
			if (buflen != 0) {
				editorSetStatusMessage(STATUS_DEFAULT);
				if (callback) callback(buf, c);
				return buf;
			}
		} else if (!iscntrl(c) && c < 128) {
			if (buflen == bufsize - 1) {
				char *grown = kilo_realloc(buf, bufsize * 2);
				if (grown) {
					buf = grown;
					bufsize *= 2;
				}
			}
			if (buflen < bufsize - 1) {
				buf[buflen++] = c;
				buf[buflen] = '\0';
			}
		}

		if (callback) callback(buf, c);
	}
}

int editorMoveCursor(int key) {
	erow *row = (E.cy >= E.numrows) ? NULL : &E.row[E.cy];
	int old_cx = E.cx;
	int old_cy = E.cy;

	switch (key) {
		case ARROW_LEFT:
			if (E.cx != 0) {
				E.cx--;
			} else if (E.cy > 0) {
				E.cy--;
				E.cx = E.row[E.cy].size;
			}
			break;
		case ARROW_RIGHT:
			if (row && E.cx < row->size) {
				E.cx++;
			} else if (row && E.cx == row->size) {
				E.cy++;
				E.cx = 0;
			}
			break;
		case ARROW_UP:
			if (E.cy != 0) {
				E.cy--;
			}
			break;
		case ARROW_DOWN:
			if (E.cy < E.numrows) {
				E.cy++;
			}
			break;
		case HOME_KEY:
			E.cx = 0;
			break;
		case END_KEY:
			if (E.cy < E.numrows)
				E.cx = E.row[E.cy].size;
			break;
	}

	row = (E.cy >= E.numrows) ? NULL : &E.row[E.cy];

	if (row) {
		if (!(key == ARROW_UP || key == ARROW_DOWN)) E.want_rx = editorRowCxToRx(row, E.cx);
		else E.cx = editorRowRxToCx(row, E.want_rx);
	}

	int rowlen = row ? row->size : 0;
	if (E.cx > rowlen) {
		E.cx = rowlen;
	}

	if (E.mode == MODE_MARK) E.redraw_rows = true;
	return (E.cx - old_cx) + (E.cy - old_cy);
}

bool in_word(int off) {
	int look_at = E.cx + off;
	if (E.cy >= E.numrows) return false;
	if (look_at < 0) return false;
	if (look_at >= E.row[E.cy].size) return false;
	char c = E.row[E.cy].chars[look_at];
	if ((c >= 'a' && c <= 'z') ||
			(c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') ||
			(c == '_'))
		return true;
	return false;
}

void editorMoveCursorWord(int key) {
	int arrow = (key == SHIFT_ARROW_LEFT ? ARROW_LEFT : ARROW_RIGHT);
	int off = (key == SHIFT_ARROW_LEFT ? -1 : 0);
	int old_cy = E.cy;
	if (!in_word(off)) while (!in_word(off)) if (E.cy != old_cy || editorMoveCursor(arrow) == 0) break;
	if (in_word(off)) while (in_word(off)) if (E.cy != old_cy || editorMoveCursor(arrow) == 0) break;
}

void editorEnterExitMark() {
	if (E.mode == MODE_INSERT) {
		E.mode = MODE_MARK;
		E.markx = E.cx;
		E.marky = E.cy;
	} else {
		E.mode = MODE_INSERT;
		editorSetStatusMessage(STATUS_DEFAULT);
		E.redraw_rows = true;
	}
}

int editorProcessKeypress() {
	static int quit_times = KILO_QUIT_TIMES;

	int c = editorReadKey();
	bool handled = true;
	// keypresses for specific modes only
	if (E.mode == MODE_INSERT) {
		switch (c) {
			case CTRL_C:
			case CTRL_X:
			case ESC:
				break;

			case KEY_F1:
			case CTRL_S:
				editorSave();
				break;

			case KEY_F2:
			case CTRL_Q:
				if (E.dirty && quit_times > 0) {
					editorSetStatusMessage("\x1b[7;91m!! Unsaved !!\x1b[m"
						"Press F2 %d more times to quit.", quit_times);
					quit_times--;
					return 0;
				}
				return 1;

			case KEY_F3:
			case CTRL_F:
				editorFind();
				break;

			case CTRL_TAB:
				if (E.cy < E.numrows && E.row[E.cy].chars[0] == '\t') {
					editorRowDelChar(&E.row[E.cy], 0);
					if (E.cx > 0) E.cx--;
					E.redraw_rows = true;
				}
				break;

			default:
				handled = false;
		}
	} else if (E.mode == MODE_MARK) {
		switch (c) {
			case KEY_F1:
			case KEY_F2:
			case KEY_F3:
			case CTRL_S:
			case CTRL_Q:
			case CTRL_F:
				break;

			case TAB:
			case CTRL_TAB:
				editorIndentMark(c);
				break;

			case CTRL_C:
				editorCopyMark();
				editorEnterExitMark();
				break;

			case CTRL_X:
				// text that could not be copied is not then cut
				if (editorCopyMark()) editorDelMark();
				break;

			case ESC:
				editorEnterExitMark();
				break;

			default:
				handled = false;
		}
	}

	// common keypresses
	if (!handled) {
		switch (c) {
			case ENTER:
				if (E.mode == MODE_MARK) editorDelMark();
				editorInsertNewline(true);
				break;
	
			case KEY_F4:
				editorEnterExitMark();
				break;
	
			case DEL_KEY:
				if (E.mode != MODE_MARK) editorMoveCursor(ARROW_RIGHT);
				// fall through
			case BACKSPACE:
			case CTRL_H:
				if (E.mode == MODE_MARK) editorDelMark();
				else editorDelChar();
				break;
	
			case PAGE_UP:
			case PAGE_DOWN:
				{
					int times = E.screenrows - 1;
					while (times--)
						editorMoveCursor(c == PAGE_UP ? ARROW_UP : ARROW_DOWN);
				}
				break;
	
			case SHIFT_ARROW_LEFT:
			case SHIFT_ARROW_RIGHT:
				editorMoveCursorWord(c);
				break;
	
			case HOME_KEY:
			case END_KEY:
			case ARROW_UP:
			case ARROW_DOWN:
			case ARROW_LEFT:
			case ARROW_RIGHT:
				editorMoveCursor(c);
				break;
	
			case CTRL_L:
				E.linenums = !E.linenums;
				E.redraw_rows = true;
				break;
	
			case CTRL_V:
				if (E.mode == MODE_MARK) editorDelMark();
				editorInsertClipboard();
				break;
	
			default:
				if (E.mode == MODE_MARK) editorDelMark();
				editorInsertChar(c);
				break;
		}
	}

	quit_times = KILO_QUIT_TIMES;
	return 0;
}

/*** init ***/

void initEditor() {
	E.cx = 0;
	E.cy = 0;
	E.rx = 0;
	E.rowoff = 0;
	E.coloff = 0;
	E.numrows = 0;
	E.rowcap = 0;
	E.row = NULL;
	E.render = NULL;
	E.hl = NULL;
	E.rsize = 0;
	E.rcap = 0;
	E.match_row = -1;
	E.nomem = false;
	E.numclipboard = 0;
	E.clipboard = NULL;
	E.dirty = 0;
	E.filename = NULL;
	E.statusmsg[0] = '\0';
	E.statusmsg_time = 0;
	E.syntax = NULL;
	E.redraw_rows = true;
	E.mode = MODE_INSERT;
	E.linenums = false;

	if (getWindowSize(&E.screenrows, &E.screencols) == -1) die("getWindowSize");
	E.screenrows -= 2;
}

static void editorFree() {
	for (int i = 0; i < E.numrows; ++i) free(E.row[i].chars);
	free(E.row);
	E.row = NULL;
	E.numrows = 0;

	editorFreeClipboard();

	free(E.render);
	E.render = NULL;
	free(E.hl);
	E.hl = NULL;

	free(E.filename);
	E.filename = NULL;
}

int main(int argc, char **argv) {
	if (argc > 2) {
		fprintf(stderr, "usage: kilo [FILE]\n");
		return 2;
	}
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
		fprintf(stderr, "kilo: not at a terminal\n");
		return 1;
	}

	enableRawMode();
	struct sigaction resize = { .sa_handler = onResize };
	sigaction(SIGWINCH, &resize, NULL);
	signal(SIGTERM, onEnd);
	signal(SIGHUP, onEnd);
	initEditor();

	const char *err = NULL;
	if (!editorScratch(KILO_SCRATCH_STEP)) err = "not enough memory";
	else if (argc == 2) err = editorOpen(argv[1]);
	if (err) {
		editorFree();
		disableRawMode();
		fprintf(stderr, "kilo: %s%s%s\n", argc == 2 ? argv[1] : "", argc == 2 ? ": " : "", err);
		return 1;
	}

	editorSetStatusMessage(STATUS_DEFAULT);

	while (1) {
		if (E.nomem) {
			E.nomem = false;
			// mark mode shows its own status line and takes neither F1 nor F2
			if (E.mode == MODE_MARK) editorEnterExitMark();
			editorSetStatusMessage(STATUS_NOMEM);
			E.redraw_rows = true;
		}
		editorRefreshScreen();
		if (editorProcessKeypress() != 0) break;
	}

	editorFree();

	write(STDOUT_FILENO, "\x1b[2J", 4);
	write(STDOUT_FILENO, "\x1b[H", 3);
	return 0;
}
