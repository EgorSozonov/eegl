//EEGL - the Extensible development Environment for GNU/Linux
//Licensed under GPLv3, see the LICENSE file (c) Egor Sozonov

//## ui.c: terminal-based user interface

//Terminal portal support, see ";help ;terminal".
//
//There are three parts:
//1. Generic code for all systems. It's the libvterm for the terminal emulator.
//3. The Unix-like implementation. Uses pseudo-tty's (pty's).
//
//For each terminal one VTerm is constructed. This uses libvterm. A version of this library is in
//this file.
//
//When a terminal portal is opened, a job is started that will be connected to the terminal
//emulator.
//
//If the terminal portal has keyboard focus, typed keys are converted to the terminal encoding
//and writing to the job over a channel.
//
//If the job produces output, it is written to the terminal emulator.  The terminal emulator
//invokes callbacks when its screen content changes.  The line range is stored in
//dirtyRowStart and dirtyRowEnd.  Once in a while, if the terminal portal is visible,
//the screen contents is drawn.
//
//When the job ends, the text is put in a buffer. Redrawing then happens from that buffer,
//decorations come from the scrollback buffer scrollback.
//When the buffer is changed it is turned into a normal buffer, the decorations in scrollback
//are no longer used.

#include "base.h"
#include "eegl.h"
#include "h/data.h"
#include "h/book.h"
#include "h/input.h"
#include "h/draw.h"
#include "h/eval.h"
#include "h/do.h"
#include "h/fileio.h"
#include "h/location.h"
#include "h/message.h"
#include "h/motor.time.h"
#include "h/motor.h"
#include "h/option.h"
#include "h/portal.h"
#include "h/regexp.h"
#include "h/script.h"
#include "h/strings.h"
#define AVOID_DUPLICATION
#include "h/ui.h"
#undef AVOID_DUPLICATION
#include "h/wheel.h"
#include "h/window.h"

#include <ctype.h> //for isdigit()
#include <errno.h> //for errno
#include <libintl.h> //for gettext()
#include <sys/file.h> //for FileStat, O_RDWR
#include <sys/ioctl.h> //for ioctl, winsize
#include <string.h> //for memset(), strcmp()
#include <stdarg.h>
#include <time.h> //for timespec_get()
#include <libintl.h> //for gettext()
#include <termcap.h>
#include <termios.h> //for tcgetattr

int fstat(int fd, struct stat* statbuf); //from sys/stat.h
int stat(const char* restrict path, struct stat* restrict buf);
#include <poll.h> //for poll

//{{{types

typedef struct termios TermIos;

private S TC_CURSOR_SHAPES[] = {
	u8"\033[2 q", //block cursor
	u8"\033[4 q", //underline cursor
	u8"\033[6 q"  //bar cursor
};
private S TC_CURSOR_DEFAULT_SHAPE = u8"\033[0 q";

//The entries are also included, the system terminfo may be incomplete and a few Eegl-specific
//entries are added.
//
//The builtin entries can be accessed with "builtin_xterm", "builtin_debug", etc.
//
//Each terminfo is a list of TinfoEntry.
//
//Entries marked with "guessed" may be wrong.
typedef struct {
	S value; //value
	Unt c;   //either a KS_xxx code (>= 0), or a K_xxx code.
} TinfoEntry;

typedef enum {
	STATUS_GET,    //send request when switching to RAW mode
	STATUS_SENT,   //did send request, checking for response
	STATUS_GOT,    //received response
	STATUS_FAIL    //timed out
} RequestProgress;

typedef struct {
	RequestProgress progress;
	Tyme start;   //when request was sent, -1 for never
} TermRequest;

//Flags for termFindSpecialKey()
pub
#define FSK_KEYCODE     0x01   //prefer key code, e.g. K_DEL instead of DEL
#define FSK_KEEP_X_KEY  0x02   //don't translate xHome to Home key
#define FSK_IN_STRING   0x04   //true in string, double quote is escaped
#define FSK_SIMPLIFY    0x08   //simplify <C-H> and <A-x>
#define FSK_FROM_PART   0x10   //left-hand-side of mapping

//}}}
//{{{vTerm (abstraction over a terminal)
//{{{types

typedef struct {
	Short row;
	Short col;
} VTermPos;

typedef struct {
	 //libvterm relies on this memory to be zeroed out before it is returned by the allocator
	 void *(*malloc)(Unt size);
	 void (*free)(void* ptr);
} VTermAllocatorFunctions;

//Specifies a rectangular screen area.
typedef struct {
	Short start_row;
	Short end_row;
	Short start_col;
	Short end_col;
} VTermRect;

typedef struct {
	S str;
	Unt len : 30;
	unsigned int initial : 1;
	unsigned int final : 1;
} VTermStringFragment;

typedef struct {
  Short rows, cols;

  VTermAllocatorFunctions* allocator;

  //Override default sizes for various structures
  Unt outbuffer_len;  //default: 4096
  Unt tmpbuffer_len;  //default: 4096
} VTermBuilder;

enum {
  VTERM_BASELINE_NORMAL,
  VTERM_BASELINE_RAISE,
  VTERM_BASELINE_LOWER,
};

typedef struct {
  VTermPos pos;
  int buttons;
#define MOUSE_BUTTON_LEFT 0x01
#define MOUSE_BUTTON_MIDDLE 0x02
#define MOUSE_BUTTON_RIGHT 0x04
  Unt flags;
#define MOUSE_WANT_CLICK 0x01
#define MOUSE_WANT_DRAG  0x02
#define MOUSE_WANT_MOVE  0x04
  //useful to add protocol?
} VTermMouseState;


typedef enum {
	//VTERM_PROP_NONE = 0
	VTERM_PROP_CURSORVISIBLE = 1, //bool
	VTERM_PROP_CURSORBLINK,       //bool
	VTERM_PROP_ALTSCREEN,         //bool
	VTERM_PROP_TITLE,             //string
	VTERM_PROP_ICONNAME,          //string
	VTERM_PROP_REVERSE,           //bool
	VTERM_PROP_CURSORSHAPE,       //number
	VTERM_PROP_MOUSE,             //number
	VTERM_PROP_FOCUSREPORT,       //bool
	VTERM_PROP_CURSORCOLOR,       //string

	VTERM_N_PROPS
} VTermProp;

typedef enum {
	VTERM_ATTR_BOLD_MASK       = 1 << 0,
	VTERM_ATTR_UNDERLINE_MASK  = 1 << 1,
	VTERM_ATTR_ITALIC_MASK     = 1 << 2,
	VTERM_ATTR_FOREGROUND_MASK = 1 << 7,
	VTERM_ATTR_BACKGROUND_MASK = 1 << 8,

	VTERM_ALL_ATTRS_MASK = (1 << 12) - 1
} VTermAttrMask;

typedef union {
	int number;
	VTermStringFragment string;
	Boole boolean;
	VTermColor color;
} VTermValue;

//All fields are optional, NULL when not used.
typedef struct {
	int (*damage)(VTermRect rect, void* user);
	int (*moverect)(VTermRect dest, VTermRect src, void* user);
	int (*movecursor)(VTermPos pos, VTermPos oldpos, int visible, void* user);
	int (*settermprop)(VTermProp prop, VTermValue* val, void* user);
	int (*resize)(int rows, int cols, void* user);
	//A line was pushed off the top of the window.
	//"cells[cols]" contains the cells of that line. Return value is unused.
	int (*sb_pushline)(int cols, Arr(ScreenCell) cells, void* user);
	int (*sb_popline)(int cols, Arr(ScreenCell) cells, void* user);
	int (*sb_clear)(void* user);
} VTermScreenCallbacks;

typedef enum {
	VTERM_DAMAGE_CELL,    /* every cell */
	VTERM_DAMAGE_ROW,     /* entire rows */
	VTERM_DAMAGE_SCREEN,  /* entire screen */
	VTERM_DAMAGE_SCROLL,  /* entire screen + scrollrect */

	VTERM_N_DAMAGES
} VTermDamageSize;

typedef enum {
	//VTERM_ATTR_NONE = 0
	VTERM_ATTR_BOLD = 1,   //bool:   1, 22
	VTERM_ATTR_UNDERLINE,  //number: 4, 21, 24
	VTERM_ATTR_ITALIC,     //bool:   3, 23
	VTERM_ATTR_FOREGROUND, //color:  30-39 90-97
	VTERM_ATTR_BACKGROUND, //color:  40-49 100-107

	VTERM_N_ATTRS
} VTermAttr;

typedef enum {
	//VTERM_VALUETYPE_NONE = 0 */
	VTERM_VALUETYPE_BOOL = 1,
	VTERM_VALUETYPE_INT,
	VTERM_VALUETYPE_STRING,
	VTERM_VALUETYPE_COLOR,

	VTERM_N_VALUETYPES
} VTermValueType;

pub STRUCT(VTermLineInfo);

//Copies of VTermState fields that the 'resize' callback might have reason to edit. 'resize'
//callback gets total control of these fields and may free-and-reallocate them if required. They
//will be copied back from the struct after the callback has returned.
typedef struct {
	VTermPos pos;                //current cursor position
	VTermLineInfo *lineinfos[2]; //[1] may be NULL
} VTermStateFields;

enum {
	VTERM_PROP_CURSORSHAPE_BLOCK = 1,
	VTERM_PROP_CURSORSHAPE_UNDERLINE,
	VTERM_PROP_CURSORSHAPE_BAR_LEFT,

	VTERM_N_PROP_CURSORSHAPES
};

enum {
  VTERM_PROP_MOUSE_NONE = 0,
  VTERM_PROP_MOUSE_CLICK,
  VTERM_PROP_MOUSE_DRAG,
  VTERM_PROP_MOUSE_MOVE,

  VTERM_N_PROP_MICE
};

typedef enum {
  VTERM_MOD_NONE  = 0x00,
  VTERM_MOD_SHIFT = 0x01,
  VTERM_MOD_ALT   = 0x02,
  VTERM_MOD_CTRL  = 0x04,

  VTERM_ALL_MODS_MASK = 0x07
} VTermModifier;

//The order here must match keycodes[] in src/keyboard.c!
typedef enum {
  VTERM_KEY_NONE,

  VTERM_KEY_ENTER,
  VTERM_KEY_TAB,
  VTERM_KEY_BACKSPACE,
  VTERM_KEY_ESCAPE,

  VTERM_KEY_UP,
  VTERM_KEY_DOWN,
  VTERM_KEY_LEFT,
  VTERM_KEY_RIGHT,

  VTERM_KEY_INS,
  VTERM_KEY_DEL,
  VTERM_KEY_HOME,
  VTERM_KEY_END,
  VTERM_KEY_PAGEUP,
  VTERM_KEY_PAGEDOWN,

  //F1 is VTERM_KEY_FUNCTION(1), F2 VTERM_KEY_FUNCTION(2), etc.
  VTERM_KEY_FUNCTION_0   = 256,
  VTERM_KEY_FUNCTION_MAX = VTERM_KEY_FUNCTION_0 + 255,

  //keypad keys
  VTERM_KEY_KP_0,
  VTERM_KEY_KP_1,
  VTERM_KEY_KP_2,
  VTERM_KEY_KP_3,
  VTERM_KEY_KP_4,
  VTERM_KEY_KP_5,
  VTERM_KEY_KP_6,
  VTERM_KEY_KP_7,
  VTERM_KEY_KP_8,
  VTERM_KEY_KP_9,
  VTERM_KEY_KP_MULT,
  VTERM_KEY_KP_PLUS,
  VTERM_KEY_KP_COMMA,
  VTERM_KEY_KP_MINUS,
  VTERM_KEY_KP_PERIOD,
  VTERM_KEY_KP_DIVIDE,
  VTERM_KEY_KP_ENTER,
  VTERM_KEY_KP_EQUAL,

  VTERM_KEY_MAX, //Must be last
  VTERM_N_KEYS = VTERM_KEY_MAX
} VTermKey;

typedef struct {
  int first;
  int last;
} Interval;

typedef struct {
	Portal* po;
	Portal* currPort;
	S user_defined;
	Unt maxrow;
	Unt offsetrow;
	Unt* prow;
	Unt* pcol;
	Unt col_start;
	Unt col_end;
} Tabpanel;


typedef Boole (*WaitFn)(Long wtime, OUT Boole* interrupted, Boole ignore_input);

//}}}
//{{{includes
//{{{utilities

#define STRFrect "(%d,%d-%d,%d)"
#define ARGSrect(r) (r).start_row, (r).start_col, (r).end_row, (r).end_col


//Expand dst to contain src as well
private void
rect_expand(VTermRect *dst, VTermRect *src) {
	if (dst->start_row > src->start_row) dst->start_row = src->start_row;
	if (dst->start_col > src->start_col) dst->start_col = src->start_col;
	if (dst->end_row   < src->end_row)   dst->end_row   = src->end_row;
	if (dst->end_col   < src->end_col)   dst->end_col   = src->end_col;
}

//Clip the dst to ensure it does not step outside of bounds
private void
rect_clip(VTermRect *dst, VTermRect *bounds) {
	if (dst->start_row < bounds->start_row) dst->start_row = bounds->start_row;
	if (dst->start_col < bounds->start_col) dst->start_col = bounds->start_col;
	if (dst->end_row   > bounds->end_row)   dst->end_row   = bounds->end_row;
	if (dst->end_col   > bounds->end_col)   dst->end_col   = bounds->end_col;
	//Ensure it doesn't end up negatively-sized
	if (dst->end_row < dst->start_row) dst->end_row = dst->start_row;
	if (dst->end_col < dst->start_col) dst->end_col = dst->start_col;
}

//True if the two rectangles are equal
private int rect_equal(VTermRect *a, VTermRect *b) {
  return (a->start_row == b->start_row)
	  && (a->start_col == b->start_col)
	  && (a->end_row   == b->end_row)
	  && (a->end_col   == b->end_col);
}

//True if small is contained entirely within big
private int
rect_contains(VTermRect *big, VTermRect *small) {
  if (small->start_row < big->start_row) return 0;
  if (small->start_col < big->start_col) return 0;
  if (small->end_row   > big->end_row)   return 0;
  if (small->end_col   > big->end_col)   return 0;
  return 1;
}

//True if the rectangles overlap at all
private int
rect_intersects(VTermRect* a, VTermRect* b) {
	if (a->start_row > b->end_row || b->start_row > a->end_row)
		return 0;
	if (a->start_col > b->end_col || b->start_col > a->end_col)
		return 0;
	return 1;
}

//A handy macro for defaulting values out of builder fields
#define DEFAULT(v, def)  ((v) ? (v) : (def))

#define VTERM_KEY_FUNCTION(n) (VTERM_KEY_FUNCTION_0+(n))

//}}}
//{{{internal

#define VTERM_MAX_COLS 1000
#define VTERM_MAX_ROWS 1000

#ifdef DEBUG
# define DEBUG_LOG(s) fprintf(stderr, s)
# define DEBUG_LOG1(s, a) fprintf(stderr, s, a)
# define DEBUG_LOG2(s, a, b) fprintf(stderr, s, a, b)
# define DEBUG_LOG3(s, a, b, c) fprintf(stderr, s, a, b, c)
#else
# define DEBUG_LOG(s)
# define DEBUG_LOG1(s, a)
# define DEBUG_LOG2(s, a, b)
# define DEBUG_LOG3(s, a, b, c)
#endif

#define ESC_S "\x1b"

#define INTERMED_MAX 16

#define CSI_ARGS_MAX 16
#define CSI_LEADER_MAX 16

#define BUFIDX_PRIMARY   0
#define BUFIDX_ALTSCREEN 1

STRUCT(VTermState);
STRUCT(VTermScreen);
STRUCT(VTerm);

typedef void VTermOutputCallback(S s, Unt len, void *user);

STRUCT(VTermGlyphInfo);

typedef struct {
	int (*text)(Byte *bytes, Unt len, void *user);
	int (*control)(Byte control, void *user);
	int (*escape)(Byte *bytes, Unt len, void *user);
	int (*csi)(Byte* leader, long args[], int argcount, S intermed, Byte command, void *user);
	int (*osc)(int command, VTermStringFragment frag, void *user);
	int (*dcs)(Byte* command, Unt commandlen, VTermStringFragment frag, void *user);
	int (*apc)(VTermStringFragment frag, void *user);
	int (*pm)(VTermStringFragment frag, void *user);
	int (*sos)(VTermStringFragment frag, void *user);
	Boole (*resize)(Short rows, Short cols, void *user);
} VTermParserCallbacks;

struct VTermLineInfo {
	Unt doublewidth:1;  //DECDWL or DECDHL line
	Unt doubleheight:2; //DECDHL line (1=top 2=bottom)
	Unt continuation:1; //Line is a flow continuation of the previous
};

typedef struct {
	int (*putglyph)(VTermGlyphInfo *info, VTermPos pos, void *user);
	int (*movecursor)(VTermPos pos, VTermPos oldpos, int visible, void *user);
	int (*scrollrect)(VTermRect rect, int downward, int rightward, void *user);
	int (*moverect)(VTermRect dest, VTermRect src, void *user);
	int (*erase)(VTermRect rect, void* user);
	int (*initpen)(void* user);
	int (*setpenattr)(VTermAttr attr, VTermValue* val, void *user);
	//Callback for setting various properties. Must return 1 if the property was accepted, or 0
	int (*settermprop)(VTermProp prop, VTermValue* val, void* user);
	int (*resize)(Short rows, Short cols, VTermStateFields* fields, void* user);
	int (*setlineinfo)(Short row, VTermLineInfo* newinfo, VTermLineInfo* oldinfo, void* user);
	int (*sb_clear)(void* user);
} VTermStateCallbacks;

struct VTerm {
	VTermAllocatorFunctions* allocator;

	int rows;
	int cols;

	struct {
		enum VTermParserState {
			VT_NORMAL,
			VT_CSI_LEADER,
			VT_CSI_ARGS,
			VT_CSI_INTERMED,
			VT_DCS_COMMAND,
			//below here are the "string states"
			VT_OSC_COMMAND,
			VT_OSC,
			VT_DCS,
			VT_APC,
			VT_PM,
			VT_SOS
		} state;

		unsigned int in_esc : 1;

		int intermedlen;
		Byte intermed[INTERMED_MAX];

		union {
			struct {
			int leaderlen;
			Byte leader[CSI_LEADER_MAX];

			int argi;
			long args[CSI_ARGS_MAX];
			} csi;
			struct {
				int command;
			} osc;
			struct {
				int commandlen;
				Byte command[CSI_LEADER_MAX];
			} dcs;
		} v;

		VTermParserCallbacks* callbacks;
		void* cbdata;

		int string_initial;

		int emit_nul;
	} parser;

	//len == malloc()ed size; cur == number of valid bytes

	VTermOutputCallback* outfunc;
	void* outdata;

	S outbuffer;
	Unt outbuffer_len;
	Unt outbuffer_cur;

	S tmpbuffer;
	Unt tmpbuffer_len;

	VTermState* state;
	VTermScreen* screen;

	int in_backspace;
};


typedef struct {
	int (*control)(Byte control, void* user);
	int (*csi)(S leader, long args[], int argcount, S intermed, Byte command, void *user);
	int (*osc)(int command, VTermStringFragment frag, void* user);
	int (*dcs)(S command, Unt commandlen, VTermStringFragment frag, void *user);
	int (*apc)(VTermStringFragment frag, void* user);
	int (*pm)(VTermStringFragment frag, void* user);
	int (*sos)(VTermStringFragment frag, void* user);
} VTermStateFallbacks;

typedef enum {
	VTERM_SELECTION_CLIPBOARD = (1<<0),
	VTERM_SELECTION_PRIMARY   = (1<<1),
	VTERM_SELECTION_SECONDARY = (1<<2),
	VTERM_SELECTION_SELECT    = (1<<3),
	VTERM_SELECTION_CUT0      = (1<<4), //also CUT1 .. CUT7 by bitshifting
} VTermSelectionMask;

typedef struct {
	int (*set)(VTermSelectionMask mask, VTermStringFragment frag, void* user);
	int (*query)(VTermSelectionMask mask, void* user);
} VTermSelectionCallbacks;

struct VTermState {
	VTerm* vt;

	VTermStateCallbacks* callbacks;
	void* cbdata;

	VTermStateFallbacks* fallbacks;
	void* fbdata;

	Unt rows;
	Unt cols;

	//Current cursor position
	VTermPos pos;

	int at_phantom; //True if we're on the "101st" phantom column to defer a wraparound

	Unt scrollregion_top;
	Unt scrollregion_bottom; //UNT means unbounded
#define SCROLLREGION_BOTTOM(state) \
		((state)->scrollregion_bottom < UNT ? (state)->scrollregion_bottom : (state)->rows)
	Unt scrollregion_left;
#define SCROLLREGION_LEFT(state)  \
		((state)->mode.leftrightmargin ? (state)->scrollregion_left : 0)
	Unt scrollregion_right; //UNT means unbounded
#define SCROLLREGION_RIGHT(state) ((state)->mode.leftrightmargin \
		&& (state)->scrollregion_right < UNT ? (state)->scrollregion_right : (state)->cols)

	//Bitvector of tab stops
	Arr(Byte) tabstops;

	//Primary and Altscreen; lineinfos[1] is lazily allocated as needed
	VTermLineInfo* lineinfos[2];

	//lineinfo will == lineinfos[0] or lineinfos[1], depending on altscreen
	VTermLineInfo* lineinfo;
#define ROWWIDTH(state,row) ((state)->lineinfo[(row)].doublewidth ? ((state)->cols / 2) : (state)->cols)
#define THISROWWIDTH(state) ROWWIDTH(state, (state)->pos.row)

	//Mouse state
	int mouse_col, mouse_row;
	int mouse_buttons;
	Unt mouse_flags;

	//Last glyph output, for Unicode recombining purposes
	Unt* combine_chars;
	Unt combine_chars_size; //Number of ELEMENTS in the above
	int combine_width; //The width of the glyph above
	VTermPos combine_pos;   //Position before movement

	struct {
		unsigned int keypad:1;
		unsigned int cursor:1;
		unsigned int autowrap:1;
		unsigned int insert:1;
		unsigned int newline:1;
		unsigned int cursor_visible:1;
		unsigned int cursor_blink:1;
		unsigned int cursor_shape:2;
		unsigned int alt_screen:1;
		unsigned int origin:1;
		unsigned int screen:1;
		unsigned int leftrightmargin:1;
		unsigned int bracketpaste:1;
		unsigned int report_focus:1;
		unsigned int modify_other_keys:1;
		unsigned int kitty_keyboard:1;
	} mode;

	int gl_set, gr_set, gsingle_set;

	CellDeco pen;

	VTermColor default_fg;
	VTermColor default_bg;

	//Saved state under DEC mode 1048/1049
	struct {
		VTermPos pos;
		CellDeco pen;

		struct {
			Unt cursor_visible:1;
			Unt cursor_blink:1;
			Unt cursor_shape:2;
		} mode;
	} saved;

  //Temporary state for DECRQSS parsing
  union {
	 char decrqss[4];
	 struct {
		Short mask;
		enum {
			SELECTION_INITIAL,
			SELECTION_SELECTED,
			SELECTION_QUERY,
			SELECTION_SET_INITIAL,
			SELECTION_SET,
			SELECTION_INVALID,
		} state : 8;
		uint32_t recvpartial;
		uint32_t sendpartial;
	 } selection;
  } tmp;

	struct {
		VTermSelectionCallbacks* callbacks;
		void *user;
		S buffer;
		Unt buflen;
	} selection;
};

struct VTermGlyphInfo {
  Unt* chars;
  int width;
};

enum {
  C1_SS3 = 0x8f,
  C1_DCS = 0x90,
  C1_CSI = 0x9b,
  C1_ST  = 0x9c,
  C1_OSC = 0x9d,
};

//}}}
//{{{utf8

private unsigned int
utf8_seqlen(long codepoint) {
  if (codepoint < 0x0000080) return 1;
  if (codepoint < 0x0000800) return 2;
  if (codepoint < 0x0010000) return 3;
  if (codepoint < 0x0200000) return 4;
  if (codepoint < 0x4000000) return 5;
  return 6;
}

//Does NOT ZERO-terminate the buffer
private int
fill_utf8(long codepoint, S str) {
	int nbytes = utf8_seqlen(codepoint);

	//This is easier done backwards
	int b = nbytes;
	while(b > 1) {
		b--;
		str[b] = 0x80 | (codepoint & 0x3f);
		codepoint >>= 6;
	}

	 switch(nbytes) {
	 case 1: str[0] =        (codepoint & 0x7f); break;
	 case 2: str[0] = 0xc0 | (codepoint & 0x1f); break;
	 case 3: str[0] = 0xe0 | (codepoint & 0x0f); break;
	 case 4: str[0] = 0xf0 | (codepoint & 0x07); break;
	 case 5: str[0] = 0xf8 | (codepoint & 0x03); break;
	 case 6: str[0] = 0xfc | (codepoint & 0x01); break;
	}

	return nbytes;
}

//}}}
//{{{parsing layer

//Flag to indicate non-final subparameters in a single CSI parameter.
//Consider
// CSI 1;2:3:4;5a
//1 4 and 5 are final.
//2 and 3 are non-final and will have this bit set
//
//Don't confuse this with the final byte of the CSI escape; 'a' in this case.
#define CSI_ARG_FLAG_MORE (1U<<31)
#define CSI_ARG_MASK      (~(1U<<31))

#define CSI_ARG_HAS_MORE(a) ((a) & CSI_ARG_FLAG_MORE)
#define CSI_ARG(a)          ((a) & CSI_ARG_MASK)

//Can't use -1 to indicate a missing argument; use this instead.
//Changed 31 to 30 to avoid an overflow warning
#define CSI_ARG_MISSING ((1<<30)-1)

#define CSI_ARG_IS_MISSING(a) (CSI_ARG(a) == CSI_ARG_MISSING)
#define CSI_ARG_OR(a,def)     (CSI_ARG(a) == CSI_ARG_MISSING ? (def) : CSI_ARG(a))
#define CSI_ARG_COUNT(a)      (CSI_ARG(a) == CSI_ARG_MISSING || CSI_ARG(a) == 0 ? 1 : CSI_ARG(a))

//}}}
//}}}
//{{{@@forward decls
private void rect_expand(VTermRect *dst, VTermRect *src);
private void rect_clip(VTermRect *dst, VTermRect *bounds);
private int rect_equal(VTermRect *a, VTermRect *b);
private int rect_contains(VTermRect *big, VTermRect *small);
private int rect_intersects(VTermRect* a, VTermRect* b);
private unsigned int utf8_seqlen(long codepoint);
private int fill_utf8(long codepoint, S str);
private int vterm_is_modify_other_keys(VTerm *vt);
private int vterm_is_kitty_keyboard(VTerm *vt);
private void vterm_keyboard_unichar(VTerm *vt, uint32_t c, VTermModifier mod);
private void vterm_keyboard_key(VTerm *vt, VTermKey key, VTermModifier mod);
private void vterm_keyboard_start_paste(VTerm *vt);
private void vterm_keyboard_end_paste(VTerm *vt);
private void * default_malloc(Unt size);
private void default_free(void *ptr);
private VTerm * vterm_build(VTermBuilder* builder);
private VTerm * vterm_new_with_allocator(int rows, int cols, VTermAllocatorFunctions* funcs);
private void vterm_free(VTerm *vt);
private void* vterm_allocator_malloc(VTerm* vt, Unt size);
private void vterm_allocator_free(VTerm *vt, void *ptr);
private void vterm_get_size(const VTerm *vt, Unt *rowsp, Unt *colsp);
private void vterm_set_size(VTerm *vt, int rows, int cols);
private void vterm_push_output_bytes(VTerm* vt, Arr(Byte) bytes, Unt len);
private void vterm_push_output_vsprintf(VTerm *vt, const char* format, va_list args);
private void vterm_push_output_sprintf(VTerm *vt, const char *format, ...);
private void vterm_push_output_sprintf_ctrl(VTerm *vt, unsigned char ctrl, const char *fmt, ...);
private void vterm_push_output_sprintf_str(VTerm* vt, unsigned char ctrl, int term, const char *fmt, ...);
private Unt vterm_output_get_buffer_current(const VTerm *vt);
private Unt vterm_output_read(VTerm *vt, S builder, Unt len);
private void vterm_scroll_rect(
		VTermRect rect,
		int downward,
		int rightward,
		int (*moverect)(VTermRect src, VTermRect dest, void *user),
		int (*eraserect)(VTermRect rect, void *user),
		void *user
);
private int bisearch(uint32_t ucs, Interval* table, int max);
private int mk_wcwidth(uint32_t ucs);
private int vterm_unicode_is_ambiguous(uint32_t codepoint);
private int vterm_is_combining(Unt codepoint);
private int vterm_get_special_pty_type_placeholder(void);
private int vterm_unicode_width(uint32_t codepoint);
private int vterm_unicode_is_combining(uint32_t codepoint);
private int vterm_get_special_pty_type(void);
private void penSetpenattr(
		VTermState* state, VTermAttr attr,
#ifdef DEBUG
		VTermValueType type,
#endif
		VTermValue* val
);
private void setpenattr_int(VTermState *state, VTermAttr attr, int number);
private void setpenattr_col(VTermState* state, VTermAttr attr, VTermColor color);
private void set_pen_col_ansi(VTermState* state, VTermAttr attr, long col);
private void vterm_state_set_default_colors(
		VTermState *state, VTermColor default_fg, VTermColor default_bg
);
private void vterm_state_newpen(VTermState* state);
private void vterm_state_resetpen(VTermState* state);
private void vterm_state_savepen(VTermState *state, int save);
private void vterm_state_get_default_colors(
		VTermState* state, OUT VTermColor* default_fg, OUT VTermColor* default_bg
);
private void vterm_state_setpen(VTermState* state, long args[], int argcount);
private int vterm_state_getpen_color(VTermColor col, int argi, long args[], Boole isFg);
private int vterm_state_getpen(VTermState* state, long args[], int);
private void output_mouse(VTermState *state, int code, int pressed, int modifiers, int col, int row);
private void vterm_mouse_move(VTerm *vt, int row, int col, VTermModifier mod);
private void vterm_mouse_button(VTerm *vt, int button, int pressed, VTermModifier mod);
private void clearcell(VTermScreen* screen, OUT ScreenCell* cell);
private ScreenCell * getcell(VTermScreen *screen, int row, int col);
private ScreenCell * alloc_buffer(VTermScreen* screen, int rows, int cols);
private void damagerect(VTermScreen* screen, VTermRect rect);
private void damagescreen(VTermScreen *screen);
private int putglyph(VTermGlyphInfo* info, VTermPos pos, void *user);
private void sb_pushline_from_row(VTermScreen* screen, int row);
private int moverect_internal(VTermRect dest, VTermRect src, void* user);
private int moverect_user(VTermRect dest, VTermRect src, void *user);
private int erase_internal(VTermRect rect, void *user);
private int erase_user(VTermRect rect, void* user);
private void vterm_rect_move(VTermRect *rect, int row_delta, int col_delta);
private int erase(VTermRect rect, void *user);
private int scrollrect(VTermRect rect, int downward, int rightward, void *user);
private int movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user);
private int setpenattr(VTermAttr attr, VTermValue* val, void* user);
private int settermprop(VTermProp prop, VTermValue *val, void *user);
private int line_popcount(ScreenCell *buffer, int row, int, int cols);
private void resize_buffer(
	 VTermScreen *screen, int bufidx, int newRows, int newCols, int active,
	 VTermStateFields *statefields
);
private int resize(Short newRows, Short newCols, VTermStateFields *fields, void *user);
private int setlineinfo(Short row, VTermLineInfo* newinfo, VTermLineInfo* oldinfo, void* user);
private int sb_clear(void *user);
private VTermScreen * screen_new(VTerm *vt);
private void vterm_screen_free(VTermScreen *screen);
private void vterm_screen_reset(VTermScreen *screen, int hard);
private Unt _get_chars(VTermScreen* screen, void* buffer, Unt len, VTermRect rect);
private Unt vterm_screen_get_text(VTermScreen* screen, S str, Unt len, VTermRect rect);
private int vterm_screen_get_cell(VTermScreen* screen, VTermPos pos, OUT ScreenCell* cell);
private VTermScreen * vterm_obtain_screen(VTerm *vt);
private void vterm_screen_enable_altscreen(VTermScreen *screen, int altscreen);
private void vterm_screen_set_callbacks(VTermScreen *screen, const VTermScreenCallbacks *callbacks, void *user);
private void vterm_screen_flush_damage(VTermScreen *screen);
private int is_intermed(unsigned char c);
private void do_control(VTerm *vt, unsigned char control);
private void do_csi(VTerm *vt, char command);
private void do_escape(VTerm* vt, Byte command);
private void string_fragment(VTerm *vt, S str, Unt len, int final);
private Unt vterm_input_write(VTerm *vt, S bytes, Unt len);
private void vterm_parser_set_callbacks(VTerm* vt, VTermParserCallbacks* callbacks, void* user);
private void statePutglyph(VTermState* state, Unt chars[], int width, VTermPos pos);
private void updatecursor(VTermState* state, VTermPos* oldpos, Boole cancel_phantom);
private void stateErase(VTermState* state, VTermRect rect);
private VTermState* vterm_state_new(VTerm* vt);
private void vterm_state_free(VTermState *state);
private void scroll(VTermState* state, VTermRect rect, int downward, int rightward);
private void linefeed(VTermState* state);
private void grow_combine_buffer(VTermState* state);
private void set_col_tabstop(VTermState *state, int col);
private void clear_col_tabstop(VTermState* state, int col);
private int is_col_tabstop(VTermState* state, int col);
private int is_cursor_in_scrollregion(VTermState* state);
private void tab(VTermState* state, int count, int direction);
private void set_lineinfo(VTermState* state, int row, Boole force);
private int on_text(S, Unt, void* user);
private int on_control(unsigned char control, void *user);
private int settermprop_bool(VTermState *state, VTermProp prop, int v);
private int settermprop_int(VTermState *state, VTermProp prop, int v);
private int settermprop_string(VTermState *state, VTermProp prop, VTermStringFragment frag);
private void savecursor(VTermState* state, int save);
private int on_escape(Arr(Byte) bytes, Unt len, void* user);
private void set_mode(VTermState* state, int num, int val);
private void request_dec_mode(VTermState* state, int num);
private int on_csi(
	S leader,
	long args[],
	int argcount,
	S intermed,
	Byte command,
	void *user
);
private Byte unbase64one(char c);
private void osc_selection(VTermState* state, VTermStringFragment frag);
private int on_osc(int command, VTermStringFragment frag, void* user);
private void request_status_string(VTermState* state, VTermStringFragment frag);
private int on_dcs(S command, Unt commandlen, VTermStringFragment frag, void *user);
private int on_apc(VTermStringFragment frag, void* user);
private int on_pm(VTermStringFragment frag, void* user);
private int on_sos(VTermStringFragment frag, void* user);
private Boole on_resize(Short rows, Short cols, void* user);
private VTermState * vterm_obtain_state(VTerm *vt);
private void vterm_state_reset(VTermState *state, int hard);
private void vterm_state_get_cursorpos(VTermState* state, VTermPos* cursorpos);
private void vterm_state_get_mousestate(VTermState* state, VTermMouseState* mousestate);
private void vterm_state_set_callbacks(VTermState* state, VTermStateCallbacks* callbacks, void* user);
private void vterm_state_set_unrecognized_fallbacks(
		VTermState* state, VTermStateFallbacks* fallbacks, void* user
);
private int vterm_state_set_termprop(VTermState* state, VTermProp prop, VTermValue* val);
private void vterm_state_focus_in(VTermState *state);
private void vterm_state_focus_out(VTermState *state);
private int cursor_color_equal(S lhs_color, S rhs_color);
private void cursor_color_copy(OUT S* to_color, S from_color);
private S cursor_color_get(S color);
private Boole parse_termwinsize(Portal *po, OUT Unt* rows, OUT Unt* cols);
private void set_term_and_win_size(Terminal *term, JobOptions *opt);
private void setup_job_options(JobOptions *opt, int rows, int cols);
private Boole mch_check_messages(void);
private void term_flush_messages(void);
private void closeFailedTerminalBook(Book* book, Book* old_curBook);
private S get_terminaloname(Expand*, int idx);
private S get_termkill_name(Expand*, int idx);
private void free_scrollback(Terminal* term);
private ChannelFdKind get_tty_part(Terminal* term);
private void term_forward_output(Terminal *term);
private void term_write_job_output(Terminal* term, S msg_arg, Unt len_arg);
private void position_cursor(Portal *po, VTermPos* pos);
private void update_cursor(Terminal *term, int redraw);
private int sendMouse(VTerm *vterm, int button, int pressed);
private int handleMouseEvent(VTerm *vterm, Unt key);
private int term_convert_key(Terminal *term, Unt c, int modmask, S buf);
private Boole term_job_running_check(Terminal* term, Boole check_job_status);
private void add_scrollback_line_to_buffer(Terminal *term, S text, Unt len);
private int equal_celattr(CellDeco *a, CellDeco *b);
private int add_empty_scrollback(Terminal *term, CellDeco *fillDeco, int lnum);
private void cleanup_scrollback(Terminal *term);
private void update_snapshot(Terminal* term);
private int forAllPortalsAndCurPort(OUT Portal **po, OUT int *did_curPor);
private void may_move_terminal_to_buffer(Terminal* term, int redraw);
private void set_terminal_mode(Terminal *term, int normal_mode);
private void cleanup_vterm(Terminal *term);
private int term_vgetc(void);
private void term_paste_register(Unt prev_c);
private void ui_cursor_shape_forced(Boole forced);
private void may_output_cursor_props(void);
private void may_set_cursor_props(Terminal *term);
private void prepare_restoreCursor_props(void);
private Unt raw_c_to_ctrl(Unt c);
private void may_toggle_cursor(Terminal *term);
private void set_dirty_snapshot(Terminal* term);
private int handle_damage(VTermRect rect, void *user);
private void term_scroll_up(Terminal* term, int start_row, int count);
private int handle_moverect(VTermRect dest, VTermRect src, void* user);
private int handle_movecursor(VTermPos pos, VTermPos, int visible, void *user);
private int handle_settermprop(VTermProp prop, VTermValue* value, void* user);
private void handleShellResize(void);
private int handle_resize(int rows, int cols, void *user);
private void limit_scrollback(Terminal *term, ArrayList* scrollback, int update_buffer);
private int handle_pushline(int cols, Arr(ScreenCell) cells, void* user);
private void handle_postponed_scrollback(Terminal *term);
private int term_after_channel_closed(Terminal* term);
private void term_line2screenline(VTermScreen* screen, VTermPos* pos, Unt max_col);
private void handle_drop_command(ListItem* item);
private int is_permitted_term_api(S func, S pat);
private void handle_call_command(Terminal* term, Channel* channel, ListItem* item);
private Unt url_decode(const char *src, const Unt len, S dst);
private void sync_shell_dir(ArrayList* gap);
private int parse_osc(int command, VTermStringFragment frag, void *user);
private int parse_csi(
	S,
	long args[],
	int argcount,
	S,
	Byte command,
	void* user
);
private void * vterm_malloc(Unt size);
private void vterm_memfree(void *ptr);
private int create_vterm(Terminal* term, int rows, int cols);
private void dump_term_color(FILE* fd, VTermColor color);
private void dump_is_corrupt(ArrayList* gap);
private void append_cell(ArrayList* gap, CellDeco* cell);
private Unt read_dump_file(FILE *fd, VTermPos* cursor_pos);
private S get_separator(int text_width, S fname);
private int get_row_number(Var *tv, Terminal *term);
private int initSubtermAndJob(
	Terminal* term,
	Var* argvar,
	Multistring* argv,
	JobOptions* opt,
	JobOptions*
);
private int create_pty_only(Terminal* term, JobOptions* opt);
private void term_free_vterm(Terminal* term);
private void prepare_to_exit(void);
private void mch_write(S s, int len);
private int isEeglXterm(S name);
private void applyBuiltinCapability(Arr(TinfoEntry) entries, int len);
private void get_term_entries(OUT int* height, OUT int* width);
private S invoke_tgetent(S tbuf, S terminalName);
private S eeTgetstr(S s, Byte **pp);
private int out_char_nf(int c);
private int can_get_termresponse(void);
private void requestSent(TermRequest* status);
private int termrequest_any_pending(void);
private void ttest(int pairs);
private void set_shellsize_inner(int width, int height, int mustset);
private void adjust_modlen(int idx);
private void accept_modifiers_for_function_keys(void);
private int endsInStar(Text code);
private void del_termcode_idx(Unt idx);
private int putStrIntoBuf(
	int offset,
	int slen,
	Text newText,
	OUT Text buffer,
	OUT int* bufLen
);
private int putStr(
	int offset,
	int slen,
	Text newText,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
);
private int modifiers2keycode(Unt modifiers, Unt* key, OUT S string);
private void handle_u7_response(int* arg, S, int);
private int add_key_to_buf(Unt key, OUT S buffer);
private int putKeyModifiersIntoTypeBuf(
	Unt key_arg,
	Unt modifiers_arg,
	int csi_len,
	int offset,
	NULLABLE OUT Text buffer,
	int* bufLen
);
private int handle_key_with_modifier(
	int arg[static 3],
	int   trail,
	int   csi_len,
	int   offset,
	NULLABLE OUT Text buffer,
	int   *bufLen
);
private int handle_key_without_modifier(
	int arg[static 3],
	int csiLen,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
);
private int handle_csi_function_key(
	int argc,
	int arg[static 3],
	int trail,
	int csi_len,
	OUT S key_name,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
);
private int handleControlSequenceIntroducer(
	S tp,
	int len,
	S argp,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen,
	S key_name,
	int* slen
);
private int handle_dcs(S tp, S argp, int len, S key_name, int* slen);
private Unt handleXKeys(Unt key);
private int mch_tcgetattr(int fd, TermIos* term);
private Unt find_term_bykeys(S src);
private void gatherTermLeaders(void);
private int keyNameEntryComparer(void const* a, void const* b);
private void req_more_codes_from_term(void);
private void got_code_from_term(S code, int len);
private void handleUnansweredRequests(void);
private int extractModifiers(Unt key, OUT Unt* modifiers, Boole doSimplify, OUT Boole* didSimplify);
private int nameToModMask(Byte c);
private int may_adjust_key_for_ctrl(int modifiers, Unt key);
private Unt may_remove_shift_modifier(Unt modifiers, Unt key);
private void initmaster(int f);
private int resize_func(int check_only);
private int mch_inchar(
	OUT S buf,
	int maxlen,
	long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
);
private int inchar_loop(
	OUT S buf,
	int maxlen,
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt,
	WaitFn wait_func,
	int (*resize_func)(int check_only)
);
private int ui_wait_for_chars_or_timer(
	Long wtime,
	WaitFn wait_func,
	OUT Boole* interrupted,
	int ignore_input
);
private Boole waitForCharOrMouse(Long msec, OUT Boole* interrupted, Boole ignore_input);
private Boole mch_char_avail(void);
private void trash_input_buf(void);
private void read_error_exit(void);
private void fillRowsWithTwoCharsWithTailingArea(
	int tplmode,
	int row_start,
	int row_end,
	int col_start,
	int col_end,
	Decoration deco
);
private void drawTextLen_for_tabpanel(
	Unt tplmode,
	S p,
	Unt len,
	Decoration deco,
	Tabpanel* tapa
);
private void draw_tabpanel_default(int tplmode, Tabpanel* tapa);
private void drawTabpanelUserdefined(int tplmode, Tabpanel* tapa);
private S startsWithPercentAndBang(Tabpanel* tapa);
private void do_by_tplmode(
	Unt tplmode,
	Unt col_start,
	Unt col_end,
	OUT Unt* pcurtab_row,
	OUT Unt* tabNr
);
//}}}
//{{{encoding
#define UNICODE_INVALID 0xFFFD

#if defined(DEBUG) && DEBUG > 1
# define DEBUG_PRINT_UTF8
#endif

struct UTF8DecoderData {
  //number of bytes remaining in this codepoint
  int bytes_remaining;

  //number of bytes total in this codepoint once it's finished
  //(for detecting overlongs)
  int bytes_total;

  int this_cp;
};

//private void init_utf8(void *data_) {
// struct UTF8DecoderData *data = data_;
// data->bytes_remaining = 0;
// data->bytes_total     = 0;
//}

//private void decode_utf8(void *data_,
//                       uint32_t cp[], int *cpi, int cplen,
//                       const char bytes[], Unt *pos, Unt bytelen)
//{
// struct UTF8DecoderData *data = data_;
//
//#ifdef DEBUG_PRINT_UTF8
// printf("BEGIN UTF-8\n");
//#endif
//
// for(; *pos < bytelen && *cpi < cplen; (*pos)++) {
//     unsigned char c = bytes[*pos];
//
//#ifdef DEBUG_PRINT_UTF8
//     printf(" pos=%zd c=%02x rem=%d\n", *pos, c, data->bytes_remaining);
//#endif
//
//     if (c < 0x20) // C0
//        return;
//     ei (c >= 0x20 && c < 0x7f) {
//        if (data->bytes_remaining) {
//           data->bytes_remaining = 0;
//           cp[(*cpi)++] = UNICODE_INVALID;
//           //avoid going over the end
//           if (*cpi >= cplen)
//              break;
//        }
//        cp[(*cpi)++] = c;
//#ifdef DEBUG_PRINT_UTF8
//        printf(" UTF-8 char: U+%04x\n", c);
//#endif
//     } ei(c == 0x7f) // DEL
//        return;
//     ei(c >= 0x80 && c < 0xc0) {
//        if (!data->bytes_remaining) {
//           cp[(*cpi)++] = UNICODE_INVALID;
//           continue;
//        }
//
//        data->this_cp <<= 6;
//        data->this_cp |= c & 0x3f;
//        data->bytes_remaining--;
//
//        if (!data->bytes_remaining) {
//#ifdef DEBUG_PRINT_UTF8
//           printf(" UTF-8 raw char U+%04x bytelen=%d ", data->this_cp, data->bytes_total);
//#endif
//           // Check for overlong sequences
//           switch(data->bytes_total) {
//           case 2:
//              if (data->this_cp <  0x0080) data->this_cp = UNICODE_INVALID;
//              break;
//           case 3:
//              if (data->this_cp <  0x0800) data->this_cp = UNICODE_INVALID;
//              break;
//           case 4:
//              if (data->this_cp < 0x10000) data->this_cp = UNICODE_INVALID;
//              break;
//           case 5:
//              if (data->this_cp < 0x200000) data->this_cp = UNICODE_INVALID;
//              break;
//           case 6:
//              if (data->this_cp < 0x4000000) data->this_cp = UNICODE_INVALID;
//              break;
//           }
//           // Now look for plain invalid ones
//           if ((data->this_cp >= 0xD800 && data->this_cp <= 0xDFFF)
//                 || data->this_cp == 0xFFFE || data->this_cp == 0xFFFF
//           )
//              data->this_cp = UNICODE_INVALID;
//#ifdef DEBUG_PRINT_UTF8
//           printf(" char: U+%04x\n", data->this_cp);
//#endif
//           cp[(*cpi)++] = data->this_cp;
//        }
//     } ei(c >= 0xc0 && c < 0xe0) {
//        if (data->bytes_remaining)
//          cp[(*cpi)++] = UNICODE_INVALID;
//
//        data->this_cp = c & 0x1f;
//        data->bytes_total = 2;
//        data->bytes_remaining = 1;
//     } ei(c >= 0xe0 && c < 0xf0) {
//        if (data->bytes_remaining)
//          cp[(*cpi)++] = UNICODE_INVALID;
//
//        data->this_cp = c & 0x0f;
//        data->bytes_total = 3;
//        data->bytes_remaining = 2;
//     } ei(c >= 0xf0 && c < 0xf8) {
//        if (data->bytes_remaining)
//          cp[(*cpi)++] = UNICODE_INVALID;
//
//        data->this_cp = c & 0x07;
//        data->bytes_total = 4;
//        data->bytes_remaining = 3;
//     } ei(c >= 0xf8 && c < 0xfc) {
//        if (data->bytes_remaining)
//          cp[(*cpi)++] = UNICODE_INVALID;
//
//        data->this_cp = c & 0x03;
//        data->bytes_total = 5;
//        data->bytes_remaining = 4;
//     } ei(c >= 0xfc && c < 0xfe) {
//        if (data->bytes_remaining)
//          cp[(*cpi)++] = UNICODE_INVALID;
//
//        data->this_cp = c & 0x01;
//        data->bytes_total = 6;
//        data->bytes_remaining = 5;
//     } else {
//        cp[(*cpi)++] = UNICODE_INVALID;
//     }
//  }
//}

//}}}
//{{{keyboard
private int
vterm_is_modify_other_keys(VTerm *vt) {
  return vt->state->mode.modify_other_keys;
}

private int
vterm_is_kitty_keyboard(VTerm *vt) {
  return vt->state->mode.kitty_keyboard;
}


private void
vterm_keyboard_unichar(VTerm *vt, uint32_t c, VTermModifier mod) {
	if (vterm_is_modify_other_keys(vt) && mod != 0) {
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "27;%d;%d~", mod+1, c);
		return;
	}

	if (vterm_is_kitty_keyboard(vt) && mod != 0) {
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%d;%du", c, mod+1);
		return;
	}

	//The shift modifier is never important for Unicode characters apart from Space
	if (c != ' ')
		mod &= ~VTERM_MOD_SHIFT;

	if (mod == 0) {
		//Normal text - ignore just shift
		Byte str[6];
		int seqlen = fill_utf8(c, str);
		vterm_push_output_bytes(vt, str, seqlen);
		return;
	}

	int needs_CSIu;
	switch(c) {
		//Special Ctrl- letters that can't be represented elsewise
		case 'i': case 'j': case 'm': case '[':
			needs_CSIu = 1;
			break;
		//Ctrl-\ ] ^ _ don't need CSUu
		case '\\': case ']': case '^': case '_':
			needs_CSIu = 0;
			break;
		//Shift-space needs CSIu
		case ' ':
			needs_CSIu = !!(mod & VTERM_MOD_SHIFT);
			break;
		//All other characters needs CSIu except for letters a-z
		default:
			needs_CSIu = (c < 'a' || c > 'z');
	}

	//ALT we can just prefix with ESC; anything else requires CSI u
	if (needs_CSIu && (mod & ~VTERM_MOD_ALT)) {
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%d;%du", c, mod+1);
		return;
	}

	if ((mod & VTERM_MOD_CTRL) != 0)
		c &= 0x1f;

	vterm_push_output_sprintf(vt, "%s%c", mod & VTERM_MOD_ALT ? ESC_S : "", c);
}

typedef struct {
	enum {
		KEYCODE_NONE,
		KEYCODE_LITERAL,
		KEYCODE_TAB,
		KEYCODE_ENTER,
		KEYCODE_SS3,
		KEYCODE_CSI,
		KEYCODE_CSI_CURSOR,
		KEYCODE_CSINUM,
		KEYCODE_KEYPAD,
	} type;
	Byte literal;
	int csinum;
} keycodes_s;

//Order here must be exactly the same as VTermKey enum!
private keycodes_s keycodes[] = {
  { KEYCODE_NONE,       0, 0 }, //NONE

  { KEYCODE_ENTER,      '\r', 0 }, //ENTER
  { KEYCODE_TAB,        '\t',  0 }, //TAB
  { KEYCODE_LITERAL,    '\x7f', 0 }, //BACKSPACE == ASCII DEL
  { KEYCODE_LITERAL,    '\x1b', 0 }, //ESCAPE

  { KEYCODE_CSI_CURSOR, 'A', 0 }, //UP
  { KEYCODE_CSI_CURSOR, 'B', 0 }, //DOWN
  { KEYCODE_CSI_CURSOR, 'D', 0 }, //LEFT
  { KEYCODE_CSI_CURSOR, 'C', 0 }, //RIGHT

  { KEYCODE_CSINUM, '~', 2 },  //INS
  { KEYCODE_CSINUM, '~', 3 },  //DEL
  { KEYCODE_CSI_CURSOR, 'H', 0 }, //HOME
  { KEYCODE_CSI_CURSOR, 'F', 0 }, //END
  { KEYCODE_CSINUM, '~', 5 },  //PAGEUP
  { KEYCODE_CSINUM, '~', 6 },  //PAGEDOWN
};

private keycodes_s keycodes_fn[] = {
  { KEYCODE_NONE,       0, 0 },   //F0 - shouldn't happen
  { KEYCODE_SS3,   'P', 0 }, //F1
  { KEYCODE_SS3,   'Q', 0 }, //F2
  { KEYCODE_SS3,   'R', 0 }, //F3
  { KEYCODE_SS3,   'S', 0 }, //F4
  { KEYCODE_CSINUM, '~', 15 }, //F5
  { KEYCODE_CSINUM, '~', 17 }, //F6
  { KEYCODE_CSINUM, '~', 18 }, //F7
  { KEYCODE_CSINUM, '~', 19 }, //F8
  { KEYCODE_CSINUM, '~', 20 }, //F9
  { KEYCODE_CSINUM, '~', 21 }, //F10
  { KEYCODE_CSINUM, '~', 23 }, //F11
  { KEYCODE_CSINUM, '~', 24 }, //F12
};

private keycodes_s keycodes_kp[] = {
  { KEYCODE_KEYPAD, '0', 'p' }, //KP_0
  { KEYCODE_KEYPAD, '1', 'q' }, //KP_1
  { KEYCODE_KEYPAD, '2', 'r' }, //KP_2
  { KEYCODE_KEYPAD, '3', 's' }, //KP_3
  { KEYCODE_KEYPAD, '4', 't' }, //KP_4
  { KEYCODE_KEYPAD, '5', 'u' }, //KP_5
  { KEYCODE_KEYPAD, '6', 'v' }, //KP_6
  { KEYCODE_KEYPAD, '7', 'w' }, //KP_7
  { KEYCODE_KEYPAD, '8', 'x' }, //KP_8
  { KEYCODE_KEYPAD, '9', 'y' }, //KP_9
  { KEYCODE_KEYPAD, '*', 'j' }, //KP_MULT
  { KEYCODE_KEYPAD, '+', 'k' }, //KP_PLUS
  { KEYCODE_KEYPAD, ',', 'l' }, //KP_COMMA
  { KEYCODE_KEYPAD, '-', 'm' }, //KP_MINUS
  { KEYCODE_KEYPAD, '.', 'n' }, //KP_PERIOD
  { KEYCODE_KEYPAD, '/', 'o' }, //KP_DIVIDE
  { KEYCODE_KEYPAD, '\n', 'M' }, //KP_ENTER
  { KEYCODE_KEYPAD, '=', 'X' }, //KP_EQUAL
};

private void
vterm_keyboard_key(VTerm *vt, VTermKey key, VTermModifier mod) {
  if (key == VTERM_KEY_NONE)
	 return;

  keycodes_s k;
  if (key < VTERM_KEY_FUNCTION_0) {
	 if (key >= sizeof(keycodes)/sizeof(keycodes[0]))
		return;
	 k = keycodes[key];
  }
  ei(key >= VTERM_KEY_FUNCTION_0 && key <= VTERM_KEY_FUNCTION_MAX) {
	 if ((key - VTERM_KEY_FUNCTION_0) >= sizeof(keycodes_fn)/sizeof(keycodes_fn[0]))
		return;
	 k = keycodes_fn[key - VTERM_KEY_FUNCTION_0];
  }
  ei(key >= VTERM_KEY_KP_0) {
	 if ((key - VTERM_KEY_KP_0) >= sizeof(keycodes_kp)/sizeof(keycodes_kp[0]))
		return;
	 k = keycodes_kp[key - VTERM_KEY_KP_0];
  }

	switch(k.type) {
	case KEYCODE_NONE:
	 break;

	case KEYCODE_TAB:
	 if (vterm_is_kitty_keyboard(vt) && mod != 0)
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "9;%du", mod+1);
	 //Shift-Tab is CSI Z but plain Tab is 0x09
	 ei(mod == VTERM_MOD_SHIFT)
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "Z");
	 ei(mod & VTERM_MOD_SHIFT)
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "1;%dZ", mod+1);
	 else
		goto case_LITERAL;
	 break;

	case KEYCODE_ENTER:
	 //Enter is CRLF in newline mode, but just LF in linefeed
	 if (vt->state->mode.newline)
		vterm_push_output_sprintf(vt, "\r\n");
	 else
		goto case_LITERAL;
	 break;

	case KEYCODE_LITERAL: case_LITERAL:
		if (vterm_is_modify_other_keys(vt) && mod != 0)
			vterm_push_output_sprintf_ctrl(vt, C1_CSI, "27;%d;%d~", mod+1, k.literal);
		ei (vterm_is_kitty_keyboard(vt) && mod == 0 && k.literal == '\x1b')
			vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%du", k.literal);
		ei ((vterm_is_kitty_keyboard(vt) && mod != 0) || (mod & (VTERM_MOD_SHIFT|VTERM_MOD_CTRL)))
			vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%d;%du", k.literal, mod+1);
		else
			vterm_push_output_sprintf(vt, mod & VTERM_MOD_ALT ? ESC_S "%c" : "%c", k.literal);
		break;

	case KEYCODE_SS3: case_SS3:
	 if (mod == 0)
		vterm_push_output_sprintf_ctrl(vt, C1_SS3, "%c", k.literal);
	 else
		goto case_CSI;
	 break;

	case KEYCODE_CSI: case_CSI:
	 if (mod == 0)
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%c", k.literal);
	 else
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "1;%d%c", mod + 1, k.literal);
	 break;

	case KEYCODE_CSINUM:
	 if (mod == 0)
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%d%c", k.csinum, k.literal);
	 else
		vterm_push_output_sprintf_ctrl(vt, C1_CSI, "%d;%d%c", k.csinum, mod + 1, k.literal);
	 break;

	case KEYCODE_CSI_CURSOR:
	 if (vt->state->mode.cursor)
		goto case_SS3;
	 else
		goto case_CSI;

	case KEYCODE_KEYPAD:
	 if (vt->state->mode.keypad) {
		k.literal = k.csinum;
		goto case_SS3;
	 }
	 else
		goto case_LITERAL;
  }
}

private void
vterm_keyboard_start_paste(VTerm *vt) {
  if (vt->state->mode.bracketpaste)
	 vterm_push_output_sprintf_ctrl(vt, C1_CSI, "200~");
}

private void
vterm_keyboard_end_paste(VTerm *vt) {
  if (vt->state->mode.bracketpaste)
	 vterm_push_output_sprintf_ctrl(vt, C1_CSI, "201~");
}

//}}}
//{{{vterm

//API functions

private void *
default_malloc(Unt size) {
	void *ptr = malloc(size);
	memset(ptr, 0, size);
	return ptr;
}

private void
default_free(void *ptr) {
	free(ptr);
}

private VTermAllocatorFunctions default_allocator = {
	&default_malloc, //malloc
	&default_free //free
};

private VTerm *
vterm_build(VTermBuilder* builder) {
	VTermAllocatorFunctions* allocator = DEFAULT(builder->allocator, &default_allocator);

	//Need to bootstrap using the allocator function directly
	VTerm *vt = (*allocator->malloc)(sizeof(VTerm));

	vt->allocator = allocator;

	vt->rows = builder->rows;
	vt->cols = builder->cols;

	vt->parser.state = VT_NORMAL;

	vt->parser.callbacks = NULL;
	vt->parser.cbdata    = NULL;

	vt->parser.emit_nul  = false;

	vt->outfunc = NULL;
	vt->outdata = NULL;

	vt->outbuffer_len = DEFAULT(builder->outbuffer_len, 4096);
	vt->outbuffer_cur = 0;
	vt->outbuffer = vterm_allocator_malloc(vt, vt->outbuffer_len);

	vt->tmpbuffer_len = DEFAULT(builder->tmpbuffer_len, 4096);
	vt->tmpbuffer = vterm_allocator_malloc(vt, vt->tmpbuffer_len);

	return vt;
}

//private VTerm *
//vterm_new(int rows, int cols) {
//  struct VTermBuilder builder;
//  memset(&builder, 0, sizeof(builder));
//  builder.rows = rows;
//  builder.cols = cols;
//  return vterm_build(&builder);
//}

private VTerm *
vterm_new_with_allocator(int rows, int cols, VTermAllocatorFunctions* funcs) {
	VTermBuilder builder;
	memset(&builder, 0, sizeof(builder));
	builder.rows = rows;
	builder.cols = cols;
	builder.allocator = funcs;
	return vterm_build(&builder);
}

private void
vterm_free(VTerm *vt) {
  if (vt->screen)
	 vterm_screen_free(vt->screen);

  if (vt->state)
	 vterm_state_free(vt->state);

  vterm_allocator_free(vt, vt->outbuffer);
  vterm_allocator_free(vt, vt->tmpbuffer);

  vterm_allocator_free(vt, vt);
}

private void*
vterm_allocator_malloc(VTerm* vt, Unt size) {
	 return (*vt->allocator->malloc)(size);
}

//Free "ptr" unless it is NULL.
private void
vterm_allocator_free(VTerm *vt, void *ptr) {
	if (ptr)
		(*vt->allocator->free)(ptr);
}

private void
vterm_get_size(const VTerm *vt, Unt *rowsp, Unt *colsp) {
	if (rowsp)
		*rowsp = vt->rows;
	if (colsp)
		*colsp = vt->cols;
}

private void
vterm_set_size(VTerm *vt, int rows, int cols) {
  if (rows < 1 || cols < 1)
	 return;

  vt->rows = rows;
  vt->cols = cols;

  if (vt->parser.callbacks && vt->parser.callbacks->resize)
	 (*vt->parser.callbacks->resize)(rows, cols, vt->parser.cbdata);
}

//private void
//vterm_output_set_callback(VTerm *vt, VTermOutputCallback *func, void *user) {
// vt->outfunc = func;
// vt->outdata = user;
//}

private void
vterm_push_output_bytes(VTerm* vt, Arr(Byte) bytes, Unt len) {
	if (vt->outfunc) {
		(vt->outfunc)(bytes, len, vt->outdata);
		return;
	}

	if (len > vt->outbuffer_len - vt->outbuffer_cur) {
		DEBUG_LOG("vterm_push_output_bytes(): buffer overflow; dropping output\n");
		return;
	}

	memcpy(vt->outbuffer + vt->outbuffer_cur, bytes, len);
	vt->outbuffer_cur += len;
}

private void
vterm_push_output_vsprintf(VTerm *vt, const char* format, va_list args) {
	Unt len = vsnprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, format, args);
	vterm_push_output_bytes(vt, vt->tmpbuffer, len);
}

private void
vterm_push_output_sprintf(VTerm *vt, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vterm_push_output_vsprintf(vt, format, args);
  va_end(args);
}

private void
vterm_push_output_sprintf_ctrl(VTerm *vt, unsigned char ctrl, const char *fmt, ...) {
	Unt cur;
	if (ctrl >= 0x80)
		cur = snprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, ESC_S "%c", ctrl - 0x40);
	else
		cur = snprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, "%c", ctrl);

	if (cur >= vt->tmpbuffer_len)
		return;

	vterm_push_output_bytes(vt, vt->tmpbuffer, cur);

	va_list args;
	va_start(args, fmt);
	vterm_push_output_vsprintf(vt, fmt, args);
	va_end(args);
}

private void
vterm_push_output_sprintf_str(VTerm* vt, unsigned char ctrl, int term, const char *fmt, ...) {
	Unt cur;
	if (ctrl) {
		if (ctrl >= 0x80)
			cur = snprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, ESC_S "%c", ctrl - 0x40);
		else
			cur = snprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, "%c", ctrl);

		if (cur >= vt->tmpbuffer_len)
			return;
		vterm_push_output_bytes(vt, vt->tmpbuffer, cur);
	}

	va_list args;
	va_start(args, fmt);
	vterm_push_output_vsprintf(vt, fmt, args);
	va_end(args);

	if (term) {
		cur = snprintf((char*)vt->tmpbuffer, vt->tmpbuffer_len, ESC_S "\\"); //ST
		if (cur >= vt->tmpbuffer_len)
			return;
		vterm_push_output_bytes(vt, vt->tmpbuffer, cur);
	}
}

private Unt
vterm_output_get_buffer_current(const VTerm *vt) {
	return vt->outbuffer_cur;
}

private Unt
vterm_output_read(VTerm *vt, S builder, Unt len) {
	if (len > vt->outbuffer_cur)
		len = vt->outbuffer_cur;

	memcpy(builder, vt->outbuffer, len);

	if (len < vt->outbuffer_cur)
		memmove(vt->outbuffer, vt->outbuffer + len, vt->outbuffer_cur - len);

	vt->outbuffer_cur -= len;

	return len;
}

//private VTermValueType
//vterm_get_prop_type(VTermProp prop) {
//  switch(prop) {
//   case VTERM_PROP_CURSORVISIBLE: return VTERM_VALUETYPE_BOOL;
//   case VTERM_PROP_CURSORBLINK:   return VTERM_VALUETYPE_BOOL;
//   case VTERM_PROP_ALTSCREEN:     return VTERM_VALUETYPE_BOOL;
//   case VTERM_PROP_TITLE:         return VTERM_VALUETYPE_STRING;
//   case VTERM_PROP_ICONNAME:      return VTERM_VALUETYPE_STRING;
//   case VTERM_PROP_REVERSE:       return VTERM_VALUETYPE_BOOL;
//   case VTERM_PROP_CURSORSHAPE:   return VTERM_VALUETYPE_INT;
//   case VTERM_PROP_MOUSE:         return VTERM_VALUETYPE_INT;
//   case VTERM_PROP_FOCUSREPORT:   return VTERM_VALUETYPE_BOOL;
//   case VTERM_PROP_CURSORCOLOR:   return VTERM_VALUETYPE_STRING;
//
//   case VTERM_N_PROPS: return 0;
// }
// return 0; /* UNREACHABLE */
//}

private void
vterm_scroll_rect(
		VTermRect rect,
		int downward,
		int rightward,
		int (*moverect)(VTermRect src, VTermRect dest, void *user),
		int (*eraserect)(VTermRect rect, void *user),
		void *user
) {
	VTermRect src;
	VTermRect dest;

	if (abs(downward)  >= rect.end_row - rect.start_row ||
		abs(rightward) >= rect.end_col - rect.start_col) {
		//Scroll more than area; just erase the lot
		(*eraserect)(rect, user);
		return;
	}

	if (rightward >= 0) {
		//rect: [XXX................]
		//src:     [----------------]
		//dest: [----------------]
		//
		dest.start_col = rect.start_col;
		dest.end_col   = rect.end_col   - rightward;
		src.start_col  = rect.start_col + rightward;
		src.end_col    = rect.end_col;
	} else {
		//rect: [................XXX]
		//src:  [----------------]
		//dest:    [----------------]
		//
		int leftward = -rightward;
		dest.start_col = rect.start_col + leftward;
		dest.end_col   = rect.end_col;
		src.start_col  = rect.start_col;
		src.end_col    = rect.end_col - leftward;
	}

	if (downward >= 0) {
		dest.start_row = rect.start_row;
		dest.end_row   = rect.end_row   - downward;
		src.start_row  = rect.start_row + downward;
		src.end_row    = rect.end_row;
	} else {
		int upward = -downward;
		dest.start_row = rect.start_row + upward;
		dest.end_row   = rect.end_row;
		src.start_row  = rect.start_row;
		src.end_row    = rect.end_row - upward;
	}

	if (moverect)
		(*moverect)(dest, src, user);

	if (downward > 0)
		rect.start_row = rect.end_row - downward;
	ei(downward < 0)
		rect.end_row = rect.start_row - downward;

	if (rightward > 0)
		rect.start_col = rect.end_col - rightward;
	ei(rightward < 0)
		rect.end_col = rect.start_col - rightward;

	(*eraserect)(rect, user);
}

//private void
//vterm_copy_cells(VTermRect dest,
//   VTermRect src,
//   void (*copycell)(VTermPos dest, VTermPos src, void *user),
//   void *user)
//{
// int downward  = src.start_row - dest.start_row;
// int rightward = src.start_col - dest.start_col;
//
// int init_row, test_row, init_col, test_col;
// int inc_row, inc_col;
//
// if (downward < 0) {
//   init_row = dest.end_row - 1;
//   test_row = dest.start_row - 1;
//   inc_row = -1;
// }
// else /* downward >= 0 */ {
//   init_row = dest.start_row;
//   test_row = dest.end_row;
//   inc_row = +1;
// }
//
// if (rightward < 0) {
//   init_col = dest.end_col - 1;
//   test_col = dest.start_col - 1;
//   inc_col = -1;
// } else /* rightward >= 0 */ {
//   init_col = dest.start_col;
//   test_col = dest.end_col;
//   inc_col = +1;
// }
//
// VTermPos pos;
// for(pos.row = init_row; pos.row != (Unt)test_row; pos.row += inc_row)
//    for(pos.col = init_col; pos.col != (Unt)test_col; pos.col += inc_col) {
//       VTermPos srcpos;
//       srcpos.row = pos.row + downward;
//       srcpos.col = pos.col + rightward;
//       (*copycell)(pos, srcpos, user);
//    }
//}

//}}}
//{{{unicode

#if !defined(WCWIDTH_FUNCTION) || !defined(IS_COMBINING_FUNCTION)

//sorted list of non-overlapping intervals of non-spacing characters
//generated by "uniset +cat=Me +cat=Mn +cat=Cf -00AD +1160-11FF +200B c"
//Replaced by the combining table from Eegl.
private Interval combining[] = {
	{0X0300, 0X036F},
	{0X0483, 0X0489},
	{0X0591, 0X05BD},
	{0X05BF, 0X05BF},
	{0X05C1, 0X05C2},
	{0X05C4, 0X05C5},
	{0X05C7, 0X05C7},
	{0X0610, 0X061A},
	{0X064B, 0X065F},
	{0X0670, 0X0670},
	{0X06D6, 0X06DC},
	{0X06DF, 0X06E4},
	{0X06E7, 0X06E8},
	{0X06EA, 0X06ED},
	{0X0711, 0X0711},
	{0X0730, 0X074A},
	{0X07A6, 0X07B0},
	{0X07EB, 0X07F3},
	{0X07FD, 0X07FD},
	{0X0816, 0X0819},
	{0X081B, 0X0823},
	{0X0825, 0X0827},
	{0X0829, 0X082D},
	{0X0859, 0X085B},
	{0X08D3, 0X08E1},
	{0X08E3, 0X0903},
	{0X093A, 0X093C},
	{0X093E, 0X094F},
	{0X0951, 0X0957},
	{0X0962, 0X0963},
	{0X0981, 0X0983},
	{0X09BC, 0X09BC},
	{0X09BE, 0X09C4},
	{0X09C7, 0X09C8},
	{0X09CB, 0X09CD},
	{0X09D7, 0X09D7},
	{0X09E2, 0X09E3},
	{0X09FE, 0X09FE},
	{0X0A01, 0X0A03},
	{0X0A3C, 0X0A3C},
	{0X0A3E, 0X0A42},
	{0X0A47, 0X0A48},
	{0X0A4B, 0X0A4D},
	{0X0A51, 0X0A51},
	{0X0A70, 0X0A71},
	{0X0A75, 0X0A75},
	{0X0A81, 0X0A83},
	{0X0ABC, 0X0ABC},
	{0X0ABE, 0X0AC5},
	{0X0AC7, 0X0AC9},
	{0X0ACB, 0X0ACD},
	{0X0AE2, 0X0AE3},
	{0X0AFA, 0X0AFF},
	{0X0B01, 0X0B03},
	{0X0B3C, 0X0B3C},
	{0X0B3E, 0X0B44},
	{0X0B47, 0X0B48},
	{0X0B4B, 0X0B4D},
	{0X0B56, 0X0B57},
	{0X0B62, 0X0B63},
	{0X0B82, 0X0B82},
	{0X0BBE, 0X0BC2},
	{0X0BC6, 0X0BC8},
	{0X0BCA, 0X0BCD},
	{0X0BD7, 0X0BD7},
	{0X0C00, 0X0C04},
	{0X0C3E, 0X0C44},
	{0X0C46, 0X0C48},
	{0X0C4A, 0X0C4D},
	{0X0C55, 0X0C56},
	{0X0C62, 0X0C63},
	{0X0C81, 0X0C83},
	{0X0CBC, 0X0CBC},
	{0X0CBE, 0X0CC4},
	{0X0CC6, 0X0CC8},
	{0X0CCA, 0X0CCD},
	{0X0CD5, 0X0CD6},
	{0X0CE2, 0X0CE3},
	{0X0D00, 0X0D03},
	{0X0D3B, 0X0D3C},
	{0X0D3E, 0X0D44},
	{0X0D46, 0X0D48},
	{0X0D4A, 0X0D4D},
	{0X0D57, 0X0D57},
	{0X0D62, 0X0D63},
	{0X0D82, 0X0D83},
	{0X0DCA, 0X0DCA},
	{0X0DCF, 0X0DD4},
	{0X0DD6, 0X0DD6},
	{0X0DD8, 0X0DDF},
	{0X0DF2, 0X0DF3},
	{0X0E31, 0X0E31},
	{0X0E34, 0X0E3A},
	{0X0E47, 0X0E4E},
	{0X0EB1, 0X0EB1},
	{0X0EB4, 0X0EBC},
	{0X0EC8, 0X0ECD},
	{0X0F18, 0X0F19},
	{0X0F35, 0X0F35},
	{0X0F37, 0X0F37},
	{0X0F39, 0X0F39},
	{0X0F3E, 0X0F3F},
	{0X0F71, 0X0F84},
	{0X0F86, 0X0F87},
	{0X0F8D, 0X0F97},
	{0X0F99, 0X0FBC},
	{0X0FC6, 0X0FC6},
	{0X102B, 0X103E},
	{0X1056, 0X1059},
	{0X105E, 0X1060},
	{0X1062, 0X1064},
	{0X1067, 0X106D},
	{0X1071, 0X1074},
	{0X1082, 0X108D},
	{0X108F, 0X108F},
	{0X109A, 0X109D},
	{0X135D, 0X135F},
	{0X1712, 0X1714},
	{0X1732, 0X1734},
	{0X1752, 0X1753},
	{0X1772, 0X1773},
	{0X17B4, 0X17D3},
	{0X17DD, 0X17DD},
	{0X180B, 0X180D},
	{0X1885, 0X1886},
	{0X18A9, 0X18A9},
	{0X1920, 0X192B},
	{0X1930, 0X193B},
	{0X1A17, 0X1A1B},
	{0X1A55, 0X1A5E},
	{0X1A60, 0X1A7C},
	{0X1A7F, 0X1A7F},
	{0X1AB0, 0X1ABE},
	{0X1B00, 0X1B04},
	{0X1B34, 0X1B44},
	{0X1B6B, 0X1B73},
	{0X1B80, 0X1B82},
	{0X1BA1, 0X1BAD},
	{0X1BE6, 0X1BF3},
	{0X1C24, 0X1C37},
	{0X1CD0, 0X1CD2},
	{0X1CD4, 0X1CE8},
	{0X1CED, 0X1CED},
	{0X1CF4, 0X1CF4},
	{0X1CF7, 0X1CF9},
	{0X1DC0, 0X1DF9},
	{0X1DFB, 0X1DFF},
	{0X20D0, 0X20F0},
	{0X2CEF, 0X2CF1},
	{0X2D7F, 0X2D7F},
	{0X2DE0, 0X2DFF},
	{0X302A, 0X302F},
	{0X3099, 0X309A},
	{0XA66F, 0XA672},
	{0XA674, 0XA67D},
	{0XA69E, 0XA69F},
	{0XA6F0, 0XA6F1},
	{0XA802, 0XA802},
	{0XA806, 0XA806},
	{0XA80B, 0XA80B},
	{0XA823, 0XA827},
	{0XA880, 0XA881},
	{0XA8B4, 0XA8C5},
	{0XA8E0, 0XA8F1},
	{0XA8FF, 0XA8FF},
	{0XA926, 0XA92D},
	{0XA947, 0XA953},
	{0XA980, 0XA983},
	{0XA9B3, 0XA9C0},
	{0XA9E5, 0XA9E5},
	{0XAA29, 0XAA36},
	{0XAA43, 0XAA43},
	{0XAA4C, 0XAA4D},
	{0XAA7B, 0XAA7D},
	{0XAAB0, 0XAAB0},
	{0XAAB2, 0XAAB4},
	{0XAAB7, 0XAAB8},
	{0XAABE, 0XAABF},
	{0XAAC1, 0XAAC1},
	{0XAAEB, 0XAAEF},
	{0XAAF5, 0XAAF6},
	{0XABE3, 0XABEA},
	{0XABEC, 0XABED},
	{0XFB1E, 0XFB1E},
	{0XFE00, 0XFE0F},
	{0XFE20, 0XFE2F},
	{0X101FD, 0X101FD},
	{0X102E0, 0X102E0},
	{0X10376, 0X1037A},
	{0X10A01, 0X10A03},
	{0X10A05, 0X10A06},
	{0X10A0C, 0X10A0F},
	{0X10A38, 0X10A3A},
	{0X10A3F, 0X10A3F},
	{0X10AE5, 0X10AE6},
	{0X10D24, 0X10D27},
	{0X10F46, 0X10F50},
	{0X11000, 0X11002},
	{0X11038, 0X11046},
	{0X1107F, 0X11082},
	{0X110B0, 0X110BA},
	{0X11100, 0X11102},
	{0X11127, 0X11134},
	{0X11145, 0X11146},
	{0X11173, 0X11173},
	{0X11180, 0X11182},
	{0X111B3, 0X111C0},
	{0X111C9, 0X111CC},
	{0X1122C, 0X11237},
	{0X1123E, 0X1123E},
	{0X112DF, 0X112EA},
	{0X11300, 0X11303},
	{0X1133B, 0X1133C},
	{0X1133E, 0X11344},
	{0X11347, 0X11348},
	{0X1134B, 0X1134D},
	{0X11357, 0X11357},
	{0X11362, 0X11363},
	{0X11366, 0X1136C},
	{0X11370, 0X11374},
	{0X11435, 0X11446},
	{0X1145E, 0X1145E},
	{0X114B0, 0X114C3},
	{0X115AF, 0X115B5},
	{0X115B8, 0X115C0},
	{0X115DC, 0X115DD},
	{0X11630, 0X11640},
	{0X116AB, 0X116B7},
	{0X1171D, 0X1172B},
	{0X1182C, 0X1183A},
	{0X119D1, 0X119D7},
	{0X119DA, 0X119E0},
	{0X119E4, 0X119E4},
	{0X11A01, 0X11A0A},
	{0X11A33, 0X11A39},
	{0X11A3B, 0X11A3E},
	{0X11A47, 0X11A47},
	{0X11A51, 0X11A5B},
	{0X11A8A, 0X11A99},
	{0X11C2F, 0X11C36},
	{0X11C38, 0X11C3F},
	{0X11C92, 0X11CA7},
	{0X11CA9, 0X11CB6},
	{0X11D31, 0X11D36},
	{0X11D3A, 0X11D3A},
	{0X11D3C, 0X11D3D},
	{0X11D3F, 0X11D45},
	{0X11D47, 0X11D47},
	{0X11D8A, 0X11D8E},
	{0X11D90, 0X11D91},
	{0X11D93, 0X11D97},
	{0X11EF3, 0X11EF6},
	{0X16AF0, 0X16AF4},
	{0X16B30, 0X16B36},
	{0X16F4F, 0X16F4F},
	{0X16F51, 0X16F87},
	{0X16F8F, 0X16F92},
	{0X1BC9D, 0X1BC9E},
	{0X1D165, 0X1D169},
	{0X1D16D, 0X1D172},
	{0X1D17B, 0X1D182},
	{0X1D185, 0X1D18B},
	{0X1D1AA, 0X1D1AD},
	{0X1D242, 0X1D244},
	{0X1DA00, 0X1DA36},
	{0X1DA3B, 0X1DA6C},
	{0X1DA75, 0X1DA75},
	{0X1DA84, 0X1DA84},
	{0X1DA9B, 0X1DA9F},
	{0X1DAA1, 0X1DAAF},
	{0X1E000, 0X1E006},
	{0X1E008, 0X1E018},
	{0X1E01B, 0X1E021},
	{0X1E023, 0X1E024},
	{0X1E026, 0X1E02A},
	{0X1E130, 0X1E136},
	{0X1E2EC, 0X1E2EF},
	{0X1E8D0, 0X1E8D6},
	{0X1E944, 0X1E94A},
	{0XE0100, 0XE01EF}
};
#endif

//auxiliary function for binary search in interval table
private int
bisearch(uint32_t ucs, Interval* table, int max) {
	int min = 0;
	int mid;

	if ((int)ucs < table[0].first || (int)ucs > table[max].last)
		return 0;
	while (max >= min) {
		mid = (min + max) / 2;
		if ((int)ucs > table[mid].last)
			min = mid + 1;
		ei ((int)ucs < table[mid].first)
			max = mid - 1;
		else
			return 1;
	}

	return 0;
}

//The following two functions define the column width of an ISO 10646 character as follows:
// - The null character (U+0000) has a column width of 0.
//
// - Other C0/C1 control characters and DEL will lead to a return value of -1.
//
// - Non-spacing and enclosing combining characters (general
//   category code Mn or Me in the Unicode database) have a column width of 0.
//
// - SOFT HYPHEN (U+00AD) has a column width of 1.
//
// - Other format characters (general category code Cf in the Unicode
//   database) and ZERO WIDTH SPACE (U+200B) have a column width of 0.
//
// - Hangul Jamo medial vowels and final consonants (U+1160-U+11FF) have a column width of 0.
//
// - Spacing characters in the East Asian Wide (W) or East Asian
//   Full-width (F) category as defined in Unicode Technical
//   Report #11 have a column width of 2.
//
// - All remaining characters (including all printable
//   ISO 8859-1 and WGL4 characters, Unicode control characters,
//   etc.) have a column width of 1.
//
//This implementation assumes that uint32_t characters are encoded in ISO 10646.

#ifdef WCWIDTH_FUNCTION
//use a provided wcwidth() function
pub int WCWIDTH_FUNCTION(uint32_t ucs);
#else
# define WCWIDTH_FUNCTION mk_wcwidth

private int
mk_wcwidth(uint32_t ucs) {
	//test for 8-bit control characters
	if (ucs == 0)
		return 0;
	if (ucs < 32 || (ucs >= 0x7f && ucs < 0xa0))
		return -1;

	//binary search in table of non-spacing characters
	if (bisearch(ucs, combining, sizeof(combining) / sizeof(Interval) - 1))
		return 0;

	//if we arrive here, ucs is not a combining or C0/C1 control character

	return 1 +
	 (ucs >= 0x1100 &&
	  (ucs <= 0x115f                    //Hangul Jamo init. consonants
			|| ucs == 0x2329 || ucs == 0x232a
			|| (ucs >= 0x2e80 && ucs <= 0xa4cf && ucs != 0x303f) //CJK ... Yi
			|| (ucs >= 0xac00 && ucs <= 0xd7a3) //Hangul Syllables
			|| (ucs >= 0xf900 && ucs <= 0xfaff) //CJK Compatibility Ideographs
			|| (ucs >= 0xfe10 && ucs <= 0xfe19) //Vertical forms
			|| (ucs >= 0xfe30 && ucs <= 0xfe6f) //CJK Compatibility Forms
			|| (ucs >= 0xff00 && ucs <= 0xff60) //Fullwidth Forms
			|| (ucs >= 0xffe0 && ucs <= 0xffe6)
			|| (ucs >= 0x20000 && ucs <= 0x2fffd)
			|| (ucs >= 0x30000 && ucs <= 0x3fffd)));
}
#endif

//sorted list of non-overlapping intervals of East Asian Ambiguous
//characters, generated by "uniset +WIDTH-A -cat=Me -cat=Mn -cat=Cf c"
private Interval ambiguous[] = {
	{ 0x00A1, 0x00A1 }, { 0x00A4, 0x00A4 }, { 0x00A7, 0x00A8 },
	{ 0x00AA, 0x00AA }, { 0x00AE, 0x00AE }, { 0x00B0, 0x00B4 },
	{ 0x00B6, 0x00BA }, { 0x00BC, 0x00BF }, { 0x00C6, 0x00C6 },
	{ 0x00D0, 0x00D0 }, { 0x00D7, 0x00D8 }, { 0x00DE, 0x00E1 },
	{ 0x00E6, 0x00E6 }, { 0x00E8, 0x00EA }, { 0x00EC, 0x00ED },
	{ 0x00F0, 0x00F0 }, { 0x00F2, 0x00F3 }, { 0x00F7, 0x00FA },
	{ 0x00FC, 0x00FC }, { 0x00FE, 0x00FE }, { 0x0101, 0x0101 },
	{ 0x0111, 0x0111 }, { 0x0113, 0x0113 }, { 0x011B, 0x011B },
	{ 0x0126, 0x0127 }, { 0x012B, 0x012B }, { 0x0131, 0x0133 },
	{ 0x0138, 0x0138 }, { 0x013F, 0x0142 }, { 0x0144, 0x0144 },
	{ 0x0148, 0x014B }, { 0x014D, 0x014D }, { 0x0152, 0x0153 },
	{ 0x0166, 0x0167 }, { 0x016B, 0x016B }, { 0x01CE, 0x01CE },
	{ 0x01D0, 0x01D0 }, { 0x01D2, 0x01D2 }, { 0x01D4, 0x01D4 },
	{ 0x01D6, 0x01D6 }, { 0x01D8, 0x01D8 }, { 0x01DA, 0x01DA },
	{ 0x01DC, 0x01DC }, { 0x0251, 0x0251 }, { 0x0261, 0x0261 },
	{ 0x02C4, 0x02C4 }, { 0x02C7, 0x02C7 }, { 0x02C9, 0x02CB },
	{ 0x02CD, 0x02CD }, { 0x02D0, 0x02D0 }, { 0x02D8, 0x02DB },
	{ 0x02DD, 0x02DD }, { 0x02DF, 0x02DF }, { 0x0391, 0x03A1 },
	{ 0x03A3, 0x03A9 }, { 0x03B1, 0x03C1 }, { 0x03C3, 0x03C9 },
	{ 0x0401, 0x0401 }, { 0x0410, 0x044F }, { 0x0451, 0x0451 },
	{ 0x2010, 0x2010 }, { 0x2013, 0x2016 }, { 0x2018, 0x2019 },
	{ 0x201C, 0x201D }, { 0x2020, 0x2022 }, { 0x2024, 0x2027 },
	{ 0x2030, 0x2030 }, { 0x2032, 0x2033 }, { 0x2035, 0x2035 },
	{ 0x203B, 0x203B }, { 0x203E, 0x203E }, { 0x2074, 0x2074 },
	{ 0x207F, 0x207F }, { 0x2081, 0x2084 }, { 0x20AC, 0x20AC },
	{ 0x2103, 0x2103 }, { 0x2105, 0x2105 }, { 0x2109, 0x2109 },
	{ 0x2113, 0x2113 }, { 0x2116, 0x2116 }, { 0x2121, 0x2122 },
	{ 0x2126, 0x2126 }, { 0x212B, 0x212B }, { 0x2153, 0x2154 },
	{ 0x215B, 0x215E }, { 0x2160, 0x216B }, { 0x2170, 0x2179 },
	{ 0x2190, 0x2199 }, { 0x21B8, 0x21B9 }, { 0x21D2, 0x21D2 },
	{ 0x21D4, 0x21D4 }, { 0x21E7, 0x21E7 }, { 0x2200, 0x2200 },
	{ 0x2202, 0x2203 }, { 0x2207, 0x2208 }, { 0x220B, 0x220B },
	{ 0x220F, 0x220F }, { 0x2211, 0x2211 }, { 0x2215, 0x2215 },
	{ 0x221A, 0x221A }, { 0x221D, 0x2220 }, { 0x2223, 0x2223 },
	{ 0x2225, 0x2225 }, { 0x2227, 0x222C }, { 0x222E, 0x222E },
	{ 0x2234, 0x2237 }, { 0x223C, 0x223D }, { 0x2248, 0x2248 },
	{ 0x224C, 0x224C }, { 0x2252, 0x2252 }, { 0x2260, 0x2261 },
	{ 0x2264, 0x2267 }, { 0x226A, 0x226B }, { 0x226E, 0x226F },
	{ 0x2282, 0x2283 }, { 0x2286, 0x2287 }, { 0x2295, 0x2295 },
	{ 0x2299, 0x2299 }, { 0x22A5, 0x22A5 }, { 0x22BF, 0x22BF },
	{ 0x2312, 0x2312 }, { 0x2460, 0x24E9 }, { 0x24EB, 0x254B },
	{ 0x2550, 0x2573 }, { 0x2580, 0x258F }, { 0x2592, 0x2595 },
	{ 0x25A0, 0x25A1 }, { 0x25A3, 0x25A9 }, { 0x25B2, 0x25B3 },
	{ 0x25B6, 0x25B7 }, { 0x25BC, 0x25BD }, { 0x25C0, 0x25C1 },
	{ 0x25C6, 0x25C8 }, { 0x25CB, 0x25CB }, { 0x25CE, 0x25D1 },
	{ 0x25E2, 0x25E5 }, { 0x25EF, 0x25EF }, { 0x2605, 0x2606 },
	{ 0x2609, 0x2609 }, { 0x260E, 0x260F }, { 0x2614, 0x2615 },
	{ 0x261C, 0x261C }, { 0x261E, 0x261E }, { 0x2640, 0x2640 },
	{ 0x2642, 0x2642 }, { 0x2660, 0x2661 }, { 0x2663, 0x2665 },
	{ 0x2667, 0x266A }, { 0x266C, 0x266D }, { 0x266F, 0x266F },
	{ 0x273D, 0x273D }, { 0x2776, 0x277F }, { 0xE000, 0xF8FF },
	{ 0xFFFD, 0xFFFD }, { 0xF0000, 0xFFFFD }, { 0x100000, 0x10FFFD }
};

private int
vterm_unicode_is_ambiguous(uint32_t codepoint) {
	return (bisearch(codepoint, ambiguous, sizeof(ambiguous) / sizeof(Interval) - 1)) ? 1 : 0;
}

#ifdef IS_COMBINING_FUNCTION
//Use a provided is_combining() function.
pub int IS_COMBINING_FUNCTION(Unt codepoint);
#else
# define IS_COMBINING_FUNCTION vterm_is_combining
private int
vterm_is_combining(Unt codepoint) {
	return bisearch(codepoint, combining, sizeof(combining) / sizeof(Interval) - 1);
}
#endif

#ifdef GET_SPECIAL_PTY_TYPE_FUNCTION
pub int GET_SPECIAL_PTY_TYPE_FUNCTION(void);
#else
# define GET_SPECIAL_PTY_TYPE_FUNCTION vterm_get_special_pty_type_placeholder
private int
vterm_get_special_pty_type_placeholder(void) {
	return 0;
}
#endif

//################################
//### The rest added by Paul Evans

private Interval fullwidth[] = {
	{ 0x1100, 0x115f },
	{ 0x231a, 0x231b },
	{ 0x2329, 0x232a },
	{ 0x23e9, 0x23ec },
	{ 0x23f0, 0x23f0 },
	{ 0x23f3, 0x23f3 },
	{ 0x25fd, 0x25fe },
	{ 0x2614, 0x2615 },
	{ 0x2648, 0x2653 },
	{ 0x267f, 0x267f },
	{ 0x2693, 0x2693 },
	{ 0x26a1, 0x26a1 },
	{ 0x26aa, 0x26ab },
	{ 0x26bd, 0x26be },
	{ 0x26c4, 0x26c5 },
	{ 0x26ce, 0x26ce },
	{ 0x26d4, 0x26d4 },
	{ 0x26ea, 0x26ea },
	{ 0x26f2, 0x26f3 },
	{ 0x26f5, 0x26f5 },
	{ 0x26fa, 0x26fa },
	{ 0x26fd, 0x26fd },
	{ 0x2705, 0x2705 },
	{ 0x270a, 0x270b },
	{ 0x2728, 0x2728 },
	{ 0x274c, 0x274c },
	{ 0x274e, 0x274e },
	{ 0x2753, 0x2755 },
	{ 0x2757, 0x2757 },
	{ 0x2795, 0x2797 },
	{ 0x27b0, 0x27b0 },
	{ 0x27bf, 0x27bf },
	{ 0x2b1b, 0x2b1c },
	{ 0x2b50, 0x2b50 },
	{ 0x2b55, 0x2b55 },
	{ 0x2e80, 0x2e99 },
	{ 0x2e9b, 0x2ef3 },
	{ 0x2f00, 0x2fd5 },
	{ 0x2ff0, 0x2ffb },
	{ 0x3000, 0x303e },
	{ 0x3041, 0x3096 },
	{ 0x3099, 0x30ff },
	{ 0x3105, 0x312f },
	{ 0x3131, 0x318e },
	{ 0x3190, 0x31ba },
	{ 0x31c0, 0x31e3 },
	{ 0x31f0, 0x321e },
	{ 0x3220, 0x3247 },
	{ 0x3250, 0x4dbf },
	{ 0x4e00, 0xa48c },
	{ 0xa490, 0xa4c6 },
	{ 0xa960, 0xa97c },
	{ 0xac00, 0xd7a3 },
	{ 0xf900, 0xfaff },
	{ 0xfe10, 0xfe19 },
	{ 0xfe30, 0xfe52 },
	{ 0xfe54, 0xfe66 },
	{ 0xfe68, 0xfe6b },
	{ 0xff01, 0xff60 },
	{ 0xffe0, 0xffe6 },
	{ 0x16fe0, 0x16fe3 },
	{ 0x17000, 0x187f7 },
	{ 0x18800, 0x18af2 },
	{ 0x1b000, 0x1b11e },
	{ 0x1b150, 0x1b152 },
	{ 0x1b164, 0x1b167 },
	{ 0x1b170, 0x1b2fb },
	{ 0x1f004, 0x1f004 },
	{ 0x1f0cf, 0x1f0cf },
	{ 0x1f18e, 0x1f18e },
	{ 0x1f191, 0x1f19a },
	{ 0x1f200, 0x1f202 },
	{ 0x1f210, 0x1f23b },
	{ 0x1f240, 0x1f248 },
	{ 0x1f250, 0x1f251 },
	{ 0x1f260, 0x1f265 },
	{ 0x1f300, 0x1f320 },
	{ 0x1f32d, 0x1f335 },
	{ 0x1f337, 0x1f37c },
	{ 0x1f37e, 0x1f393 },
	{ 0x1f3a0, 0x1f3ca },
	{ 0x1f3cf, 0x1f3d3 },
	{ 0x1f3e0, 0x1f3f0 },
	{ 0x1f3f4, 0x1f3f4 },
	{ 0x1f3f8, 0x1f43e },
	{ 0x1f440, 0x1f440 },
	{ 0x1f442, 0x1f4fc },
	{ 0x1f4ff, 0x1f53d },
	{ 0x1f54b, 0x1f54e },
	{ 0x1f550, 0x1f567 },
	{ 0x1f57a, 0x1f57a },
	{ 0x1f595, 0x1f596 },
	{ 0x1f5a4, 0x1f5a4 },
	{ 0x1f5fb, 0x1f64f },
	{ 0x1f680, 0x1f6c5 },
	{ 0x1f6cc, 0x1f6cc },
	{ 0x1f6d0, 0x1f6d2 },
	{ 0x1f6d5, 0x1f6d5 },
	{ 0x1f6eb, 0x1f6ec },
	{ 0x1f6f4, 0x1f6fa },
	{ 0x1f7e0, 0x1f7eb },
	{ 0x1f90d, 0x1f971 },
	{ 0x1f973, 0x1f976 },
	{ 0x1f97a, 0x1f9a2 },
	{ 0x1f9a5, 0x1f9aa },
	{ 0x1f9ae, 0x1f9ca },
	{ 0x1f9cd, 0x1f9ff },
	{ 0x1fa70, 0x1fa73 },
	{ 0x1fa78, 0x1fa7a },
	{ 0x1fa80, 0x1fa82 },
	{ 0x1fa90, 0x1fa95 },
};

private int
vterm_unicode_width(uint32_t codepoint) {
	if (bisearch(codepoint, fullwidth, sizeof(fullwidth) / sizeof(fullwidth[0]) - 1))
		return 2;

	return WCWIDTH_FUNCTION(codepoint);
}

private int
vterm_unicode_is_combining(uint32_t codepoint) {
	return IS_COMBINING_FUNCTION(codepoint);
}

private int
vterm_get_special_pty_type(void) {
	return GET_SPECIAL_PTY_TYPE_FUNCTION();
}

//}}}
//{{{pen

//Some conveniences

private void
penSetpenattr(
		VTermState* state, VTermAttr attr,
#ifdef DEBUG
		VTermValueType type,
#endif
		VTermValue* val
) {
#ifdef DEBUG
  if (type != vterm_get_attr_type(attr)) {
	 DEBUG_LOG3("Cannot set attr %d as it has type %d, not type %d\n",
		  attr, vterm_get_attr_type(attr), type);
	 return;
  }
#endif
	if (state->callbacks && state->callbacks->setpenattr)
		(*state->callbacks->setpenattr)(attr, val, state->cbdata);
}

private void
setpenattr_int(VTermState *state, VTermAttr attr, int number) {
	VTermValue val;
	val.number = number;
	penSetpenattr(
			state, attr,
#ifdef DEBUG
			VTERM_VALUETYPE_INT,
#endif
			&val
	);
}

private void
setpenattr_col(VTermState* state, VTermAttr attr, VTermColor color) {
	VTermValue val;
	val.color = color;
	penSetpenattr(
			state, attr,
#ifdef DEBUG
			VTERM_VALUETYPE_COLOR,
#endif
			&val
	);
}

//Set color by ANSI code
private void
set_pen_col_ansi(VTermState* state, VTermAttr attr, long col) {
	setpenattr_col(state, attr, col);
}

private void
vterm_state_set_default_colors(
		VTermState *state, VTermColor default_fg, VTermColor default_bg
) {
	state->default_fg = default_fg;
	state->default_bg = default_bg;
}

private void
vterm_state_newpen(VTermState* state) {
	//90% grey so that pure white is brighter
	vterm_state_set_default_colors(state, state->default_fg, state->default_bg);
}

private void
vterm_state_resetpen(VTermState* state) {
	state->pen.flags = 0;

	state->pen.fg = state->default_fg;
	setpenattr_col(state, VTERM_ATTR_FOREGROUND, state->default_fg);
	state->pen.bg = state->default_bg;
	setpenattr_col(state, VTERM_ATTR_BACKGROUND, state->default_bg);
}

private void
vterm_state_savepen(VTermState *state, int save) {
	if (save) {
		state->saved.pen = state->pen;
	} else {
		state->pen = state->saved.pen;
		setpenattr_col( state, VTERM_ATTR_FOREGROUND, state->pen.fg);
		setpenattr_col( state, VTERM_ATTR_BACKGROUND, state->pen.bg);
	}
}

private void
vterm_state_get_default_colors(
		VTermState* state, OUT VTermColor* default_fg, OUT VTermColor* default_bg
) {
	*default_fg = state->default_fg;
	*default_bg = state->default_bg;
}

//Main function to apply decorations. SGR - ECMA-48 8.3.117
private void
vterm_state_setpen(VTermState* state, long args[], int argcount) {
	int argi = 0;
	int value;

	while (argi < argcount) {
		//This logic is easier to do 'done' backwards; set it true, and make it
		//false again in the 'default' case
		int done = 1;

		long arg;
		switch(arg = CSI_ARG(args[argi])) {
		case CSI_ARG_MISSING:
		case 0: //Reset
			vterm_state_resetpen(state);
			break;

		case 1: { //Bold on
			state->pen.flags |= DECO_BOLD;
			break;
		}

		case 3: //Italic on
			state->pen.flags |= DECO_ITALIC;
			break;

		case 4: //Underline
			state->pen.flags |= DECO_UNDERLINE;
			if (CSI_ARG_HAS_MORE(args[argi])) {
				argi++;
				switch(CSI_ARG(args[argi])) {
				case 0:
					state->pen.flags &= ~DECO_UNDERLINE;
					break;
				case 1:
					state->pen.flags |= DECO_UNDERLINE;
					break;
				case 3:
					state->pen.flags |= DECO_UNDERCURL;
					break;
				}
			}
			break;

		case 22: //Bold off
			state->pen.flags &= ~DECO_BOLD;
			break;

		case 23: //Italic off
			state->pen.flags &= ~DECO_ITALIC;
			break;

		case 24: //Underline off
			state->pen.flags &= ~DECO_UNDERLINE;
			setpenattr_int(state, VTERM_ATTR_UNDERLINE, 0);
			break;

		case 30: case 31: case 32: case 33:
		case 34: case 35: case 36: case 37: //Foreground color ANSI palette
			value = CSI_ARG(args[argi]) - 30;
			set_pen_col_ansi(state, VTERM_ATTR_FOREGROUND, value);
			break;

		case 38: //Foreground color alternative palette
			if (argcount - argi < 1)
				return;
			argi += 2;
			setpenattr_col(state, VTERM_ATTR_FOREGROUND, state->pen.fg);
			break;

		case 39: //Foreground colour default
			state->pen.fg = state->default_fg;
			setpenattr_col(state, VTERM_ATTR_FOREGROUND, state->pen.fg);
			break;

		case 40: case 41: case 42: case 43:
		case 44: case 45: case 46: case 47: //Background color ANSI palette
			value = CSI_ARG(args[argi]) - 40;
			set_pen_col_ansi(state, VTERM_ATTR_BACKGROUND, value);
			break;

		case 48: //Background color alternative palette
			if (argcount - argi < 1)
				return;
			argi += 2;
			setpenattr_col(state, VTERM_ATTR_BACKGROUND, state->pen.bg);
			break;

		case 49: //Default background
			state->pen.bg = state->default_bg;
			setpenattr_col(state, VTERM_ATTR_BACKGROUND, state->pen.bg);
			break;

		case 90: case 91: case 92: case 93:
		case 94: case 95: case 96: case 97: //Foreground color high-intensity ANSI palette
			value = CSI_ARG(args[argi]) - 90 + 8;
			set_pen_col_ansi(state, VTERM_ATTR_FOREGROUND, value);
			break;

		case 100: case 101: case 102: case 103:
		case 104: case 105: case 106: case 107: //Background color high-intensity ANSI palette
			value = CSI_ARG(args[argi]) - 100 + 8;
			set_pen_col_ansi(state, VTERM_ATTR_BACKGROUND, value);
			break;

		default:
			done = 0;
			break;
		}

		 if (!done) {
			 DEBUG_LOG1("libvterm: Unhandled CSI SGR %ld\n", arg);
		 }

		 while(CSI_ARG_HAS_MORE(args[argi++]))
			 {}
	}
}

//Forming termcode to change color
private int
vterm_state_getpen_color(VTermColor col, int argi, long args[], Boole isFg) {
	if (col < 8) {
		 args[argi++] = (col + (isFg ? 30 : 40));
	} ei (col < 16) {
		 args[argi++] = (col - 8 + (isFg ? 90 : 100));
	} else {
		 args[argi++] = CSI_ARG_FLAG_MORE | (isFg ? 38 : 48);
		 args[argi++] = CSI_ARG_FLAG_MORE | 5;
		 args[argi++] = col;
	}
	return argi;
}

private int
vterm_state_getpen(VTermState* state, long args[], int) {
	int argi = 0;

	if ((state->pen.flags & DECO_BOLD) != 0)
		args[argi++] = 1;

	if ((state->pen.flags & DECO_ITALIC) != 0)
		args[argi++] = 3;

	if ((state->pen.flags & DECO_UNDERLINE) != 0)
		args[argi++] = 4;
	if ((state->pen.flags & DECO_UNDERCURL) != 0)
		args[argi++] = 4 | CSI_ARG_FLAG_MORE, args[argi++] = 3;


	argi = vterm_state_getpen_color(state->pen.fg, argi, args, true);
	argi = vterm_state_getpen_color(state->pen.bg, argi, args, false);

	return argi;
}

//}}}
//{{{mouse

private void
output_mouse(VTermState *state, int code, int pressed, int modifiers, int col, int row) {
	modifiers <<= 2;

	vterm_push_output_sprintf_ctrl(
			state->vt, C1_CSI, "<%d;%d;%d%c", code | modifiers, col + 1, row + 1, pressed ? 'M' : 'm'
	);
}

private void
vterm_mouse_move(VTerm *vt, int row, int col, VTermModifier mod) {
  VTermState *state = vt->state;

  if (col == state->mouse_col && row == state->mouse_row)
	 return;

  state->mouse_col = col;
  state->mouse_row = row;

  if ((state->mouse_flags & MOUSE_WANT_DRAG && state->mouse_buttons) ||
	  (state->mouse_flags & MOUSE_WANT_MOVE)) {
	 int button = state->mouse_buttons & MOUSE_BUTTON_LEFT ? 1 :
					  state->mouse_buttons & MOUSE_BUTTON_MIDDLE ? 2 :
					  state->mouse_buttons & MOUSE_BUTTON_RIGHT ? 3 : 4;
	 output_mouse(state, button - 1 + 0x20, 1, mod, col, row);
  }
}

private void
vterm_mouse_button(VTerm *vt, int button, int pressed, VTermModifier mod) {
  VTermState *state = vt->state;

  int old_buttons = state->mouse_buttons;

  if (button > 0 && button <= 3) {
	 if (pressed)
		state->mouse_buttons |= (1 << (button - 1));
	 else
		state->mouse_buttons &= ~(1 << (button - 1));
  }

  /* Most of the time we don't get button releases from 4/5/6/7 */
  if (state->mouse_buttons == old_buttons && button < 4)
	 return;
  if (!(state->mouse_flags & MOUSE_WANT_CLICK))
	 return;

  if (!state->mouse_flags)
	 return;

  if (button < 4) {
	 output_mouse(state, button - 1, pressed, mod, state->mouse_col, state->mouse_row);
  } ei(button < 8) {
	 output_mouse(state, button-4 + 0x40, pressed, mod, state->mouse_col, state->mouse_row);
  }
}

//}}}
//{{{screen

#define UNICODE_SPACE 0x20
#define UNICODE_LINEFEED 0x0a

#undef DEBUG_REFLOW

struct VTermScreen {
	VTerm* vt;
	VTermState* state;

	const VTermScreenCallbacks* callbacks;
	void* cbdata;

	VTermDamageSize damage_merge;
	//start_row == -1 => no damage
	VTermRect damaged;
	VTermRect pending_scrollrect;
	int pending_scroll_downward, pending_scroll_rightward;

	Short rows;
	Short cols;

	Unt global_reverse : 1;
	Unt reflow : 1;

	//Primary and Altscreen. buffers[1] is lazily allocated as needed
	ScreenCell* buffers[2];

	//buffer will == buffers[0] or buffers[1], depending on altscreen
	ScreenCell* buffer;

	//buffer for a single screen row used in scrollback storage callbacks
	ScreenCell* sb_buffer;

	CellDeco pen;
};

private void
clearcell(VTermScreen* screen, OUT ScreenCell* cell) {
  cell->chars[0] = 0;
  cell->deco = screen->pen;
}

private ScreenCell *
getcell(VTermScreen *screen, int row, int col) {
	if (row < 0 || (Unt)row >= screen->rows)
		return NULL;
	if (col < 0 || (Unt)col >= screen->cols)
		return NULL;
	if (!screen->buffer)
		return NULL;
	return screen->buffer + (screen->cols * row) + col;
}

private ScreenCell *
alloc_buffer(VTermScreen* screen, int rows, int cols) {
	ScreenCell* new_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * rows * cols);

	for(int row = 0; row < rows; row++) {
		for(int col = 0; col < cols; col++) {
			clearcell(screen, &new_buffer[row * cols + col]);
		}
	}

	return new_buffer;
}

private void
damagerect(VTermScreen* screen, VTermRect rect) {
	VTermRect emit;

	switch(screen->damage_merge) {
	case VTERM_DAMAGE_CELL:
		//Always emit damage event
		emit = rect;
		break;

	case VTERM_DAMAGE_ROW:
		//Emit damage longer than one row. Try to merge with existing damage in the same row */
		if (rect.end_row > rect.start_row + 1) {
			//Bigger than 1 line - flush existing, emit this
			vterm_screen_flush_damage(screen);
			emit = rect;
		} ei(screen->damaged.start_row == SHORT) {
			//None stored yet
			screen->damaged = rect;
			return;
		} ei(rect.start_row == screen->damaged.start_row) {
			//Merge with the stored line
			if (screen->damaged.start_col > rect.start_col)
				screen->damaged.start_col = rect.start_col;
			if (screen->damaged.end_col < rect.end_col)
				screen->damaged.end_col = rect.end_col;
			return;
		} else {
			//Emit the currently stored line, store a new one
			emit = screen->damaged;
			screen->damaged = rect;
		}
		break;

	case VTERM_DAMAGE_SCREEN:
	case VTERM_DAMAGE_SCROLL:
		//Never emit damage event
		if (screen->damaged.start_row == SHORT)
		  screen->damaged = rect;
		else {
		  rect_expand(&screen->damaged, &rect);
		}
		return;

  default:
	  DEBUG_LOG1("TODO: Maybe merge damage for level %d\n", screen->damage_merge);
	  return;
  }

  if (screen->callbacks && screen->callbacks->damage)
	  (*screen->callbacks->damage)(emit, screen->cbdata);
}

private void
damagescreen(VTermScreen *screen) {
  VTermRect rect = {0,0,0,0};
  rect.end_row = screen->rows;
  rect.end_col = screen->cols;

  damagerect(screen, rect);
}

private int
putglyph(VTermGlyphInfo* info, VTermPos pos, void *user) {
  VTermScreen *screen = user;
  ScreenCell *cell = getcell(screen, pos.row, pos.col);

  if (!cell)
	 return 0;

  Unt i;
  for(i = 0; i < MAX_COMBINED_SYMBOLS && info->chars[i]; i++) {
	  cell->chars[i] = info->chars[i];
	  cell->deco = screen->pen;
  }
  if (i < MAX_COMBINED_SYMBOLS)
	  cell->chars[i] = 0;

  for(int col = 1; col < info->width; col++) {
	  ScreenCell *onecell = getcell(screen, pos.row, pos.col + col);
	  if (onecell == NULL)
		  break;
	  onecell->chars[0] = UNT;
  }

  VTermRect rect;
  rect.start_row = pos.row;
  rect.end_row   = pos.row+1;
  rect.start_col = pos.col;
  rect.end_col   = pos.col+info->width;

  damagerect(screen, rect);

  return 1;
}

private void
sb_pushline_from_row(VTermScreen* screen, int row) {
	VTermPos pos;
	pos.row = row;
	for (pos.col = 0; pos.col < screen->cols; pos.col++)
		vterm_screen_get_cell(screen, pos, OUT screen->sb_buffer + pos.col);

	(screen->callbacks->sb_pushline)(screen->cols, screen->sb_buffer, screen->cbdata);
}

private int
moverect_internal(VTermRect dest, VTermRect src, void* user) {
	VTermScreen *screen = user;

	if (screen->callbacks && screen->callbacks->sb_pushline &&
		dest.start_row == 0 && dest.start_col == 0 &&        //starts top-left corner
		dest.end_col == screen->cols &&                      //full width
		screen->buffer == screen->buffers[BUFIDX_PRIMARY]) { //not altscreen
		for(Unt row = 0; row < src.start_row; row++)
			sb_pushline_from_row(screen, row);
	}

	int cols = src.end_col - src.start_col;
	int downward = src.start_row - dest.start_row;

	int init_row, test_row, inc_row;
	if (downward < 0) {
		init_row = dest.end_row - 1;
		test_row = dest.start_row - 1;
		inc_row  = -1;
	} else {
		init_row = dest.start_row;
		test_row = dest.end_row;
		inc_row  = +1;
	}

  for(int row = init_row; row != test_row; row += inc_row)
	 memmove(getcell(screen, row, dest.start_col),
				getcell(screen, row + downward, src.start_col),
				cols * sizeof(ScreenCell));

  return 1;
}

private int
moverect_user(VTermRect dest, VTermRect src, void *user) {
  VTermScreen *screen = user;

  if (screen->callbacks && screen->callbacks->moverect) {
	 if (screen->damage_merge != VTERM_DAMAGE_SCROLL)
		//Avoid an infinite loop
		vterm_screen_flush_damage(screen);

	 if ((*screen->callbacks->moverect)(dest, src, screen->cbdata))
		return 1;
  }

  damagerect(screen, dest);

  return 1;
}

private int
erase_internal(VTermRect rect, void *user) {
	VTermScreen *screen = user;

	for(Unt row = rect.start_row; row < screen->state->rows && row < rect.end_row; row++) {
		for(Unt col = rect.start_col; col < rect.end_col; col++) {
			ScreenCell *cell = getcell(screen, row, col);

			if (!cell) {
				DEBUG_LOG2("libvterm: erase_internal() position invalid: %d / %d", row, col);
				return 1;
			}

			cell->chars[0] = 0;
			cell->deco = (CellDeco){
			  //Only copy .fg and .bg; leave things like rv in reset state
			  .fg = screen->pen.fg,
			  .bg = screen->pen.bg,
			};
		}
	}

	return 1;
}

private int
erase_user(VTermRect rect, void* user) {
	VTermScreen *screen = user;

	damagerect(screen, rect);

	return 1;
}

//Move "rect" "row_delta" down and "col_delta" right. Do not check boundaries.
private void
vterm_rect_move(VTermRect *rect, int row_delta, int col_delta) {
	rect->start_row += row_delta; rect->end_row += row_delta;
	rect->start_col += col_delta; rect->end_col += col_delta;
}

private int
erase(VTermRect rect, void *user) {
	erase_internal(rect, user);
	return erase_user(rect, user);
}

private int
scrollrect(VTermRect rect, int downward, int rightward, void *user) {
	VTermScreen *screen = user;

	if (screen->damage_merge != VTERM_DAMAGE_SCROLL) {
		vterm_scroll_rect(rect, downward, rightward, moverect_internal, erase_internal, screen);
		vterm_screen_flush_damage(screen);
		vterm_scroll_rect(rect, downward, rightward, moverect_user, erase_user, screen);
		return 1;
	}

	if (screen->damaged.start_row != SHORT && !rect_intersects(&rect, &screen->damaged)) {
		vterm_screen_flush_damage(screen);
	}

	if (screen->pending_scrollrect.start_row == SHORT) {
		screen->pending_scrollrect = rect;
		screen->pending_scroll_downward  = downward;
		screen->pending_scroll_rightward = rightward;
	} ei(rect_equal(&screen->pending_scrollrect, &rect)
			&& ((screen->pending_scroll_downward  == 0 && downward  == 0)
				|| (screen->pending_scroll_rightward == 0 && rightward == 0))
	) {
		screen->pending_scroll_downward  += downward;
		screen->pending_scroll_rightward += rightward;
	} else {
		vterm_screen_flush_damage(screen);

		screen->pending_scrollrect = rect;
		screen->pending_scroll_downward  = downward;
		screen->pending_scroll_rightward = rightward;
	}

	vterm_scroll_rect(rect, downward, rightward, moverect_internal, erase_internal, screen);

	if (screen->damaged.start_row == SHORT)
		return 1;

	if (rect_contains(&rect, &screen->damaged)) {
		 //Scroll region entirely contains the damage; just move it
		 vterm_rect_move(&screen->damaged, -downward, -rightward);
		 rect_clip(&screen->damaged, &rect);
	}
	//There are a number of possible cases here, but lets restrict this to only
	//the common case where we might actually gain some performance by
	//optimising it. Namely, a vertical scroll that neatly cuts the damage region in half.
	ei (rect.start_col <= screen->damaged.start_col
			 && rect.end_col >= screen->damaged.end_col
			 && rightward == 0
	) {
		if (screen->damaged.start_row >= rect.start_row
				 && screen->damaged.start_row  < rect.end_row
		) {
			screen->damaged.start_row -= downward;
			if (screen->damaged.start_row < rect.start_row)
			  screen->damaged.start_row = rect.start_row;
			if (screen->damaged.start_row > rect.end_row)
			  screen->damaged.start_row = rect.end_row;
			}
			if (screen->damaged.end_row >= rect.start_row && screen->damaged.end_row  < rect.end_row) {
				screen->damaged.end_row -= downward;
				if (screen->damaged.end_row < rect.start_row)
					screen->damaged.end_row = rect.start_row;
				if (screen->damaged.end_row > rect.end_row)
					screen->damaged.end_row = rect.end_row;
			}
	} else {
		DEBUG_LOG2("TODO: Just flush and redo damaged=" STRFrect " rect=" STRFrect "\n",
		  ARGSrect(screen->damaged), ARGSrect(rect));
	}

	return 1;
}

private int
movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user) {
  VTermScreen *screen = user;

  if (screen->callbacks && screen->callbacks->movecursor)
	 return (*screen->callbacks->movecursor)(pos, oldpos, visible, screen->cbdata);

  return 0;
}

//Set user screen properties
private int
setpenattr(VTermAttr attr, VTermValue* val, void* user) {
	VTermScreen *screen = user;

	switch(attr) {
	case VTERM_ATTR_BOLD:
		screen->pen.flags |= val->boolean*DECO_BOLD;
		return 1;
	case VTERM_ATTR_UNDERLINE:
		screen->pen.flags |= val->number*DECO_UNDERLINE;
		return 1;
	case VTERM_ATTR_ITALIC:
		screen->pen.flags |= val->boolean*DECO_ITALIC;
		return 1;
	case VTERM_ATTR_FOREGROUND:
		screen->pen.fg = val->color;
		return 1;
	case VTERM_ATTR_BACKGROUND:
		screen->pen.bg = val->color;
		return 1;

	case VTERM_N_ATTRS:
		return 0;
	}

	return 0;
}

private int
settermprop(VTermProp prop, VTermValue *val, void *user) {
  VTermScreen *screen = user;

	switch(prop) {
	case VTERM_PROP_ALTSCREEN:
		if (val->boolean && !screen->buffers[BUFIDX_ALTSCREEN])
			return 0;

		screen->buffer = val->boolean ? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];
		//only send a damage event on disable; because during enable there's an
		//erase that sends a damage anyway
		if (!val->boolean)
			damagescreen(screen);
		break;
	  case VTERM_PROP_REVERSE:
		screen->global_reverse = val->boolean;
		damagescreen(screen);
		break;
	 default:
		; //ignore
	}

  if (screen->callbacks && screen->callbacks->settermprop)
	 return (*screen->callbacks->settermprop)(prop, val, screen->cbdata);

  return 1;
}

//How many cells are non-blank
//Returns the position of the first blank cell in the trailing blank end
private int
line_popcount(ScreenCell *buffer, int row, int, int cols) {
  int col = cols - 1;
  while(col >= 0 && buffer[row * cols + col].chars[0] == 0)
	 col--;
  return col + 1;
}

#define REFLOW (screen->reflow)

private void
resize_buffer(
	 VTermScreen *screen, int bufidx, int newRows, int newCols, int active,
	 VTermStateFields *statefields
) {
  int old_rows = screen->rows;
  int old_cols = screen->cols;

  ScreenCell *old_buffer = screen->buffers[bufidx];
  VTermLineInfo *old_lineinfo = statefields->lineinfos[bufidx];

  ScreenCell *new_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * newRows * newCols);
  VTermLineInfo *new_lineinfo = vterm_allocator_malloc(screen->vt, sizeof(new_lineinfo[0]) * newRows);

  //Find the final row of old buffer content
  int old_row = old_rows - 1;
  int new_row = newRows - 1;

  VTermPos old_cursor = statefields->pos;
  VTermPos new_cursor = { SHORT, SHORT };

#ifdef DEBUG_REFLOW
  fprintf(stderr, "Resizing from %dx%d to %dx%d; cursor was at (%d,%d)\n",
		old_cols, old_rows, newCols, newRows, old_cursor.col, old_cursor.row);
#endif

	//Keep track of the final row that is knonw to be blank, so we know what
	//spare space we have for scrolling into
	Unt final_blank_row = newRows;

	while(old_row >= 0) {
		int old_row_end = old_row;
		//TODO: Stop if dwl or dhl
		while(REFLOW && old_lineinfo && old_row >= 0 && old_lineinfo[old_row].continuation)
			old_row--;
		int old_row_start = old_row;

		int width = 0;
		for(int row = old_row_start; row <= old_row_end; row++) {
		  if (REFLOW && row < (old_rows - 1) && old_lineinfo[row + 1].continuation)
			 width += old_cols;
		  else
			 width += line_popcount(old_buffer, row, old_rows, old_cols);
		}

		if (final_blank_row == (Unt)(new_row + 1) && width == 0)
			final_blank_row = new_row;

		int new_height = REFLOW
			? width ? (width + newCols - 1) / newCols : 1
			: 1;

		int new_row_end = new_row;
		int new_row_start = new_row - new_height + 1;

		old_row = old_row_start;
		int old_col = 0;

		int spare_rows = newRows - final_blank_row;

		if (new_row_start < 0 && //we'd fall off the top
			  spare_rows >= 0 && //we actually have spare rows
			  (!active || new_cursor.row == SHORT || ((int)new_cursor.row - new_row_start) < newRows)
		){
			//Attempt to scroll content down into the blank rows at the bottom to make it fit
			int downwards = -new_row_start;
			if (downwards > spare_rows)
				downwards = spare_rows;
			int rowcount = newRows - downwards;

#ifdef DEBUG_REFLOW
			fprintf(stderr, "  scroll %d rows +%d downwards\n", rowcount, downwards);
#endif

			memmove(
				&new_buffer[downwards*newCols], &new_buffer[0], rowcount*newCols*sizeof(ScreenCell)
			);
			memmove(
				&new_lineinfo[downwards], &new_lineinfo[0], rowcount*sizeof(new_lineinfo[0])
			);

			new_row += downwards;
			new_row_start += downwards;
			new_row_end += downwards;

			if (new_cursor.row != SHORT)
				new_cursor.row += downwards;

			final_blank_row += downwards;
	}

#ifdef DEBUG_REFLOW
	fprintf(stderr, "  rows [%d..%d] <- [%d..%d] width=%d\n",
		  new_row_start, new_row_end, old_row_start, old_row_end, width);
#endif

	if (new_row_start < 0) {
		 if ((Unt)old_row_start <= old_cursor.row && old_cursor.row < (Unt)old_row_end) {
			new_cursor.row = 0;
			new_cursor.col = old_cursor.col;
			if (new_cursor.col >= (Unt)newCols)
				new_cursor.col = newCols - 1;
		}
		break;
	 }

		for (new_row = new_row_start, old_row = old_row_start; new_row <= new_row_end; new_row++) {
			int count = width >= newCols ? newCols : width;
			width -= count;

			int new_col = 0;

			while(count) {
			  //TODO: This could surely be done a lot faster by memcpy()'ing the entire range
			  new_buffer[new_row * newCols + new_col] = old_buffer[old_row * old_cols + old_col];

			  if (old_cursor.row == (Unt)old_row && old_cursor.col == (Unt)old_col)
				  new_cursor.row = new_row, new_cursor.col = new_col;

			  old_col++;
			  if (old_col == old_cols) {
				  old_row++;

				  if (!REFLOW) {
					  new_col++;
					  break;
				  }
				  old_col = 0;
			  }

			  new_col++;
			  count--;
			}

			if (old_cursor.row == (Unt)old_row && old_cursor.col >= (Unt)old_col) {
				 new_cursor.row = new_row, new_cursor.col = (old_cursor.col - old_col + new_col);
				 if (new_cursor.col >= (Unt)newCols)
					 new_cursor.col = newCols - 1;
			}

			while(new_col < newCols) {
			  clearcell(screen, &new_buffer[new_row * newCols + new_col]);
			  new_col++;
			}

			new_lineinfo[new_row].continuation = (new_row > new_row_start);
		}

		old_row = old_row_start - 1;
		new_row = new_row_start - 1;
	}

	if ((int)old_cursor.row <= old_row) {
		//cursor would have moved entirely off the top of the screen; lets just
		//bring it within range
		new_cursor.row = 0, new_cursor.col = old_cursor.col;
		if (new_cursor.col >= (Unt)newCols)
			new_cursor.col = newCols - 1;
	}

	//We really expect the cursor position to be set by now Unfortunately we do get here when
	//"newRows" is one.  We don't want to crash, so until the above code is fixed let's just set
	//the cursor.
	if (active && (new_cursor.row == SHORT || new_cursor.col == SHORT)) {
		//fprintf(stderr, "screen_resize failed to update cursor position\n");
		//abort();
		if (new_cursor.row == SHORT)
			new_cursor.row = 0;
		if (new_cursor.col == SHORT)
			new_cursor.col = 0;
	}

	if (old_row >= 0 && bufidx == BUFIDX_PRIMARY) {
		//Push spare lines to scrollback buffer
		if (screen->callbacks && screen->callbacks->sb_pushline)
			for(int row = 0; row <= old_row; row++)
			  sb_pushline_from_row(screen, row);
		if (active)
			statefields->pos.row -= (old_row + 1);
	}
	if (new_row >= 0 && bufidx == BUFIDX_PRIMARY &&
		screen->callbacks && screen->callbacks->sb_popline) {
		//Try to backfill rows by popping scrollback buffer */
		while(new_row >= 0) {
			VTermPos pos;
			if (!(screen->callbacks->sb_popline(old_cols, screen->sb_buffer, screen->cbdata)))
			  break;

			pos.row = new_row;
			for(pos.col = 0;
				 pos.col < (Unt)old_cols && pos.col < (Unt)newCols;
				 pos.col++
			) {
				ScreenCell *src = &screen->sb_buffer[pos.col];
				ScreenCell *dst = &new_buffer[pos.row * newCols + pos.col];

				for(int i = 0; i < MAX_COMBINED_SYMBOLS; i++) {
					dst->chars[i] = src->chars[i];
					if (!src->chars[i])
						break;
				}

				dst->deco = src->deco;
			}
			for( ; (int)pos.col < newCols; pos.col++)
				clearcell(screen, &new_buffer[pos.row * newCols + pos.col]);
			new_row--;

			if (active)
			  statefields->pos.row++;
		}
	}
	if (new_row >= 0) {
		//Scroll new rows back up to the top and fill in blanks at the bottom
		int moverows = newRows - new_row - 1;
		memmove(
			&new_buffer[0],
			&new_buffer[(new_row + 1) * newCols],
			moverows * newCols * sizeof(ScreenCell)
		);
		memmove(&new_lineinfo[0], &new_lineinfo[new_row + 1], moverows * sizeof(new_lineinfo[0]));

		new_cursor.row -= (new_row + 1);

		for(new_row = moverows; new_row < newRows; new_row++) {
			for(int col = 0; col < newCols; col++)
				clearcell(screen, &new_buffer[new_row * newCols + col]);
			new_lineinfo[new_row] = (VTermLineInfo){ 0 };
		}
	}

	vterm_allocator_free(screen->vt, old_buffer);
	screen->buffers[bufidx] = new_buffer;

	vterm_allocator_free(screen->vt, old_lineinfo);
	statefields->lineinfos[bufidx] = new_lineinfo;

	if (active)
		statefields->pos = new_cursor;

	return;
}

private int
resize(Short newRows, Short newCols, VTermStateFields *fields, void *user) {
	VTermScreen *screen = user;

	int altscreen_active = (screen->buffers[BUFIDX_ALTSCREEN] && screen->buffer == screen->buffers[BUFIDX_ALTSCREEN]);

	int old_rows = (int)screen->rows;
	int old_cols = (int)screen->cols;

	if (newCols > old_cols) {
		//Ensure that ->sb_buffer is large enough for a new or and old row */
		if (screen->sb_buffer)
			vterm_allocator_free(screen->vt, screen->sb_buffer);

		if (newCols > VTERM_MAX_COLS)
			newCols = VTERM_MAX_COLS;

		screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * newCols);
	}

	if (newRows > VTERM_MAX_ROWS)
		newRows = VTERM_MAX_ROWS;

	resize_buffer(screen, 0, newRows, newCols, !altscreen_active, fields);
	if (screen->buffers[BUFIDX_ALTSCREEN])
		resize_buffer(screen, 1, newRows, newCols, altscreen_active, fields);
	ei(newRows != (int)old_rows) {
		//We don't need a full resize of the altscreen because it isn't enabled
		//but we should at least keep the lineinfo the right size */
		vterm_allocator_free(screen->vt, fields->lineinfos[BUFIDX_ALTSCREEN]);

		VTermLineInfo *new_lineinfo = vterm_allocator_malloc(screen->vt, sizeof(new_lineinfo[0]) * newRows);
		for (int row = 0; row < newRows; row++)
			new_lineinfo[row] = (VTermLineInfo){ 0 };

		fields->lineinfos[BUFIDX_ALTSCREEN] = new_lineinfo;
	}

	screen->buffer = altscreen_active ? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];

	screen->rows = newRows;
	screen->cols = newCols;

	if (newCols <= (int)old_cols) {
		if (screen->sb_buffer)
			vterm_allocator_free(screen->vt, screen->sb_buffer);

		screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * newCols);
	}

	damagescreen(screen);

	if (screen->callbacks && screen->callbacks->resize)
		return (*screen->callbacks->resize)(newRows, newCols, screen->cbdata);

	return 1;
}

private int
setlineinfo(Short row, VTermLineInfo* newinfo, VTermLineInfo* oldinfo, void* user) {
	VTermScreen *screen = user;

	if (newinfo->doublewidth != oldinfo->doublewidth
		  || newinfo->doubleheight != oldinfo->doubleheight
	) {
		for(Short col = 0; col < screen->cols; col++) {
			ScreenCell *cell = getcell(screen, row, col);
			if (!cell) {
				DEBUG_LOG2("libvterm: setlineinfo() position invalid: %d / %d", row, col);
				return 1;
			}
		}

		VTermRect rect;
		rect.start_row = row;
		rect.end_row   = row + 1;
		rect.start_col = 0;
		rect.end_col   = newinfo->doublewidth ? screen->cols / 2 : screen->cols;
		damagerect(screen, rect);

		if (newinfo->doublewidth) {
			rect.start_col = screen->cols / 2;
			rect.end_col   = screen->cols;

			erase_internal(rect, user);
		}
	}

  return 1;
}

private int
sb_clear(void *user) {
  VTermScreen *screen = user;

  if (screen->callbacks && screen->callbacks->sb_clear)
	 if ((*screen->callbacks->sb_clear)(screen->cbdata))
		return 1;

  return 0;
}

private VTermStateCallbacks state_cbs = {
  &putglyph, //putglyph
  &movecursor, //movecursor
  &scrollrect, //scrollrect
  NULL, //moverect
  &erase, //erase
  NULL, //initpen
  &setpenattr, //setpenattr
  &settermprop, //settermprop
  &resize, //resize
  &setlineinfo, //setlineinfo
  &sb_clear, //sb_clear
};

//Allocate a new screen and return it. Return NULL when out of memory.
private VTermScreen *
screen_new(VTerm *vt) {
	VTermState *state = vterm_obtain_state(vt);
	if (!state)
		return NULL;

	VTermScreen *screen = vterm_allocator_malloc(vt, sizeof(VTermScreen));
	Unt rows, cols;
	vterm_get_size(vt, OUT &rows, OUT &cols);

	screen->vt = vt;
	screen->state = state;

	screen->damage_merge = VTERM_DAMAGE_CELL;
	screen->damaged.start_row = -1;
	screen->pending_scrollrect.start_row = -1;

	screen->rows = rows;
	screen->cols = cols;

	screen->global_reverse = false;
	screen->reflow = false;

	screen->callbacks = NULL;
	screen->cbdata    = NULL;

	screen->buffers[BUFIDX_PRIMARY] = alloc_buffer(screen, rows, cols);

	screen->buffer = screen->buffers[BUFIDX_PRIMARY];

	screen->sb_buffer = vterm_allocator_malloc(screen->vt, sizeof(ScreenCell) * cols);

	vterm_state_set_callbacks(screen->state, &state_cbs, screen);

	return screen;
}

private void
vterm_screen_free(VTermScreen *screen) {
  vterm_allocator_free(screen->vt, screen->buffers[BUFIDX_PRIMARY]);
  if (screen->buffers[BUFIDX_ALTSCREEN])
	 vterm_allocator_free(screen->vt, screen->buffers[BUFIDX_ALTSCREEN]);

  vterm_allocator_free(screen->vt, screen->sb_buffer);

  vterm_allocator_free(screen->vt, screen);
}

private void
vterm_screen_reset(VTermScreen *screen, int hard) {
  screen->damaged.start_row = -1;
  screen->pending_scrollrect.start_row = -1;
  vterm_state_reset(screen->state, hard);
  vterm_screen_flush_damage(screen);
}

private Unt
_get_chars(VTermScreen* screen, void* buffer, Unt len, VTermRect rect) {
	Unt outpos = 0;
	int padding = 0;

#define PUT(c)                                            \
	Unt thislen = utf8_seqlen(c);                          \
	if (buffer && outpos + thislen <= len)                 \
		outpos += fill_utf8((c), (Byte *)buffer + outpos);  \
	else                                                   \
		outpos += thislen;

	for (Unt row = rect.start_row; row < rect.end_row; row++) {
		for (Unt col = rect.start_col; col < rect.end_col; col++) {
			ScreenCell *cell = getcell(screen, row, col);

			if (!cell) {
				DEBUG_LOG2("libvterm: _get_chars() position invalid: %d / %d", row, col);
				return 1;
			}
			if (cell->chars[0] == 0)
				//Erased cell, might need a space
				padding++;
			ei(cell->chars[0] == (uint32_t)-1)
				//Gap behind a double-width char, do nothing
				;
			else {
				while(padding) {
					PUT(UNICODE_SPACE);
					padding--;
				}
				for(Unt i = 0; i < MAX_COMBINED_SYMBOLS && cell->chars[i]; i++) {
					PUT(cell->chars[i]);
				}
			}
		}

		if ((int)row < rect.end_row - 1) {
			PUT(UNICODE_LINEFEED);
			padding = 0;
		}
	}

	return outpos;
}

private Unt
vterm_screen_get_text(VTermScreen* screen, S str, Unt len, VTermRect rect) {
	return _get_chars(screen, str, len, rect);
}

//Copy internal to external representation of a screen cell
private int
vterm_screen_get_cell(VTermScreen* screen, VTermPos pos, OUT ScreenCell* cell) {
	ScreenCell* intcell = getcell(screen, pos.row, pos.col);

	if (!intcell)
		return 0;

	for(Unt i = 0; i < MAX_COMBINED_SYMBOLS; i++) {
		cell->chars[i] = intcell->chars[i];
		if (!intcell->chars[i])
			break;
	}

	cell->deco = intcell->deco;

	return 1;
}

//private int
//vterm_screen_is_eol(VTermScreen const* screen, VTermPos pos) {
//  // This cell is EOL if this and every cell to the right is black
//  for(; pos.col < screen->cols; pos.col++) {
//     ScreenCell* cell = getcell(screen, pos.row, pos.col);
//     if (cell->chars[0] != 0)
//        return 0;
//  }
//
//  return 1;
//}

private VTermScreen *
vterm_obtain_screen(VTerm *vt) {
	if (vt->screen)
		return vt->screen;

	vt->screen = screen_new(vt);
	return vt->screen;
}

private void
vterm_screen_enable_altscreen(VTermScreen *screen, int altscreen) {
  if (!screen->buffers[BUFIDX_ALTSCREEN] && altscreen) {
	 Unt rows, cols;
	 vterm_get_size(screen->vt, &rows, &cols);

	 screen->buffers[BUFIDX_ALTSCREEN] = alloc_buffer(screen, rows, cols);
  }
}

private void
vterm_screen_set_callbacks(VTermScreen *screen, const VTermScreenCallbacks *callbacks, void *user) {
  screen->callbacks = callbacks;
  screen->cbdata = user;
}

private void
vterm_screen_flush_damage(VTermScreen *screen) {
  if (screen->pending_scrollrect.start_row != SHORT) {
	 vterm_scroll_rect(screen->pending_scrollrect, screen->pending_scroll_downward, screen->pending_scroll_rightward,
		  moverect_user, erase_user, screen);

	 screen->pending_scrollrect.start_row = SHORT;
  }

  if (screen->damaged.start_row != SHORT) {
	  if (screen->callbacks && screen->callbacks->damage)
		  (*screen->callbacks->damage)(screen->damaged, screen->cbdata);

	  screen->damaged.start_row = SHORT;
	}
}

//private void
//vterm_screen_set_damage_merge(VTermScreen *screen, VTermDamageSize size) {
//  vterm_screen_flush_damage(screen);
//  screen->damage_merge = size;
//}

//static int
//attrs_differ(VTermAttrMask deco, ScreenCell *a, ScreenCell *b) {
//  if ((deco & VTERM_ATTR_BOLD_MASK)       && (a->pen.bold != b->pen.bold))
//     return 1;
//  if ((deco & VTERM_ATTR_UNDERLINE_MASK)  && (a->pen.underline != b->pen.underline))
//     return 1;
//  if ((deco & VTERM_ATTR_ITALIC_MASK)     && (a->pen.italic != b->pen.italic))
//     return 1;
//  if ((deco & VTERM_ATTR_BLINK_MASK)      && (a->pen.blink != b->pen.blink))
//     return 1;
//  if ((deco & VTERM_ATTR_REVERSE_MASK)    && (a->pen.reverse != b->pen.reverse))
//     return 1;
//  if ((deco & VTERM_ATTR_CONCEAL_MASK)    && (a->pen.conceal != b->pen.conceal))
//     return 1;
//  if ((deco & VTERM_ATTR_STRIKE_MASK)     && (a->pen.strike != b->pen.strike))
//     return 1;
//  if ((deco & VTERM_ATTR_FONT_MASK)       && (a->pen.font != b->pen.font))
//     return 1;
//  if ((deco & VTERM_ATTR_FOREGROUND_MASK) && !vterm_color_is_equal(&a->pen.fg, &b->pen.fg))
//     return 1;
//  if ((deco & VTERM_ATTR_BACKGROUND_MASK) && !vterm_color_is_equal(&a->pen.bg, &b->pen.bg))
//     return 1;
//  if ((deco & VTERM_ATTR_SMALL_MASK)    && (a->pen.small != b->pen.small))
//     return 1;
//  if ((deco & VTERM_ATTR_BASELINE_MASK)    && (a->pen.baseline != b->pen.baseline))
//     return 1;
//
//  return 0;
//}

//private int
//vterm_screen_get_attrs_extent(
//   const VTermScreen *screen, VTermRect *extent, VTermPos pos, VTermAttrMask deco
//) {
//  ScreenCell *target = getcell(screen, pos.row, pos.col);
//
//  // TODO: bounds check
//  extent->start_row = pos.row;
//  extent->end_row   = pos.row + 1;
//
//  if (extent->start_col == UNT)
//     extent->start_col = 0;
//  if (extent->end_col == UNT)
//     extent->end_col = screen->cols;
//
//  Unt col;
//  for(col = pos.col - 1; col >= extent->start_col; col--) {
//     if (attrs_differ(deco, target, getcell(screen, pos.row, col)))
//        break;
//  }
//  extent->start_col = col + 1;
//
//  for(col = pos.col + 1; col < extent->end_col; col++) {
//     if (attrs_differ(deco, target, getcell(screen, pos.row, col)))
//        break;
//  }
//  extent->end_col = col - 1;
//
//  return 1;
//}


//private void
//reset_default_colours(VTermScreen *screen, ScreenCell *buffer) {
//  for (Unt row = 0; row <= screen->rows - 1; row++) {
//     for (Unt col = 0; col <= screen->cols - 1; col++) {
//        ScreenCell *cell = &buffer[row * screen->cols + col];
//        if (VTERM_COLOR_IS_DEFAULT_FG(&cell->pen.fg))
//           cell->pen.fg = screen->pen.fg;
//        if (VTERM_COLOR_IS_DEFAULT_BG(&cell->pen.bg))
//           cell->pen.bg = screen->pen.bg;
//     }
//  }
//}

//private void
//vterm_screen_set_default_colors(
//   VTermScreen *screen, const VTermColor* default_fg, const VTermColor *default_bg
//) {
// vterm_state_set_default_colors(screen->state, default_fg, default_bg);
//
// if (default_fg && VTERM_COLOR_IS_DEFAULT_FG(&screen->pen.fg)) {
//   screen->pen.fg = *default_fg;
//   screen->pen.fg.type = (screen->pen.fg.type & ~VTERM_COLOR_DEFAULT_MASK)
//                       | VTERM_COLOR_DEFAULT_FG;
// }
//
// if (default_bg && VTERM_COLOR_IS_DEFAULT_BG(&screen->pen.bg)) {
//   screen->pen.bg = *default_bg;
//   screen->pen.bg.type = (screen->pen.bg.type & ~VTERM_COLOR_DEFAULT_MASK)
//                       | VTERM_COLOR_DEFAULT_BG;
// }
//
// reset_default_colours(screen, screen->buffers[0]);
// if (screen->buffers[1])
//   reset_default_colours(screen, screen->buffers[1]);
//}

//}}}
//{{{parser

#undef DEBUG_PARSER

private int
is_intermed(unsigned char c) {
	return c >= 0x20 && c <= 0x2f;
}

private void
do_control(VTerm *vt, unsigned char control) {
	if (vt->parser.callbacks && vt->parser.callbacks->control)
		if ((*vt->parser.callbacks->control)(control, vt->parser.cbdata))
			return;

	DEBUG_LOG1("libvterm: Unhandled control 0x%02x\n", control);
}

private void
do_csi(VTerm *vt, char command) {
#ifdef DEBUG_PARSER
	printf("Parsed CSI args as:\n", arglen, args);
	printf(" leader: %s\n", vt->parser.v.csi.leader);
	for (int argi = 0; argi < vt->parser.v.csi.argi; argi++) {
		printf(" %lu", CSI_ARG(vt->parser.v.csi.args[argi]));
		if (!CSI_ARG_HAS_MORE(vt->parser.v.csi.args[argi]))
			printf("\n");
	  printf(" intermed: %s\n", vt->parser.intermed);
	}
#endif

	if (vt->parser.callbacks && vt->parser.callbacks->csi)
		if ((*vt->parser.callbacks->csi)(
				vt->parser.v.csi.leaderlen ? vt->parser.v.csi.leader : NULL,
				vt->parser.v.csi.args,
				vt->parser.v.csi.argi,
				vt->parser.intermedlen ? vt->parser.intermed : NULL,
				command,
				vt->parser.cbdata)
		)
			return;

  DEBUG_LOG1("libvterm: Unhandled CSI %c\n", command);
}

private void
do_escape(VTerm* vt, Byte command) {
	Byte seq[INTERMED_MAX + 1];

	Unt len = vt->parser.intermedlen;
	strncpy((char*)seq, (char*)vt->parser.intermed, len);
	seq[len++] = command;
	seq[len]   = 0;

	if (vt->parser.callbacks && vt->parser.callbacks->escape) {
		if ((*vt->parser.callbacks->escape)(seq, len, vt->parser.cbdata))
			return;
	}

	DEBUG_LOG1("libvterm: Unhandled escape ESC 0x%02x\n", command);
}

private void
string_fragment(VTerm *vt, S str, Unt len, int final) {
	VTermStringFragment frag;

	frag.str = str;
	frag.len = len;
	frag.initial = vt->parser.string_initial;
	frag.final = final;

	switch(vt->parser.state) {
	case VT_OSC:
		if (vt->parser.callbacks && vt->parser.callbacks->osc)
			(*vt->parser.callbacks->osc)(vt->parser.v.osc.command, frag, vt->parser.cbdata);
		break;

	case VT_DCS:
		if (vt->parser.callbacks && vt->parser.callbacks->dcs)
			(*vt->parser.callbacks->dcs)(
					vt->parser.v.dcs.command, vt->parser.v.dcs.commandlen, frag, vt->parser.cbdata
			);
		break;

	case VT_APC:
		if (vt->parser.callbacks && vt->parser.callbacks->apc)
			(*vt->parser.callbacks->apc)(frag, vt->parser.cbdata);
		break;

	case VT_PM:
		if (vt->parser.callbacks && vt->parser.callbacks->pm)
			(*vt->parser.callbacks->pm)(frag, vt->parser.cbdata);
		break;

	case VT_SOS:
		if (vt->parser.callbacks && vt->parser.callbacks->sos)
			(*vt->parser.callbacks->sos)(frag, vt->parser.cbdata);
		break;

	case VT_NORMAL:
	case VT_CSI_LEADER:
	case VT_CSI_ARGS:
	case VT_CSI_INTERMED:
	case VT_OSC_COMMAND:
	case VT_DCS_COMMAND:
		break;
	}

	vt->parser.string_initial = false;
}

private Unt
vterm_input_write(VTerm *vt, S bytes, Unt len) {
	Unt pos = 0;
	S string_start = NULL;  //init to avoid gcc warning

	vt->in_backspace = 0;          //Count down with BS key and activate when it reaches 1

	switch(vt->parser.state) {
	case VT_NORMAL:
	case VT_CSI_LEADER:
	case VT_CSI_ARGS:
	case VT_CSI_INTERMED:
	case VT_OSC_COMMAND:
	case VT_DCS_COMMAND:
		string_start = NULL;
		break;
	case VT_OSC:
	case VT_DCS:
	case VT_APC:
	case VT_PM:
	case VT_SOS:
		string_start = bytes;
		break;
	}

#define ENTER_STATE(st)        do { vt->parser.state = st; string_start = NULL; } while(0)
#define ENTER_NORMAL_STATE()   ENTER_STATE(VT_NORMAL)

#define IS_STRING_STATE()      (vt->parser.state >= VT_OSC_COMMAND)

	for( ; pos < len; pos++) {
		Byte c = bytes[pos];
		int c1_allowed = 0;

		if (c == 0x00 || c == 0x7f) { //NUL, DEL
			if (IS_STRING_STATE()) {
				string_fragment(vt, string_start, bytes + pos - string_start, false);
				string_start = bytes + pos + 1;
			}
			if (vt->parser.emit_nul)
				do_control(vt, c);
			continue;
		}
		if (c == 0x18 || c == 0x1a) { //CAN, SUB
			vt->parser.in_esc = false;
			ENTER_NORMAL_STATE();
			if (vt->parser.emit_nul)
				do_control(vt, c);
			continue;
		} ei (c == 0x1b) { //ESC
			vt->parser.intermedlen = 0;
			if (!IS_STRING_STATE())
				vt->parser.state = VT_NORMAL;
			vt->parser.in_esc = true;
			continue;
		} ei (c == 0x07 && IS_STRING_STATE()) {//BEL, can stand for ST in VT_OSC or VT_DCS state
			//fallthrough
		} ei (c < 0x20) { //other C0
			if (vt->parser.state == VT_SOS)
				continue; //All other C0s permitted in SOS

			if (vterm_get_special_pty_type() == 2) {
				if (c == 0x08) //BS
					//Set the trick for BS output after a sequence, to delay backspace activation
					if (pos + 2 < len && bytes[pos + 1] == 0x20 && bytes[pos + 2] == 0x08)
					vt->in_backspace = 2; //Trigger when count down to 1
			}
			if (IS_STRING_STATE())
				string_fragment(vt, string_start, bytes + pos - string_start, false);
			do_control(vt, c);
			if (IS_STRING_STATE())
				string_start = bytes + pos + 1;
			continue;
		}
		//else fallthrough

		Unt string_len = bytes + pos - string_start;

		if (vt->parser.in_esc) {
			//Hoist an ESC letter into a C1 if we're not in a string mode
			//Always accept ESC \ == ST even in string mode
			if (!vt->parser.intermedlen &&
				 c >= 0x40 && c < 0x60 &&
				 ((!IS_STRING_STATE() || c == 0x5c))) {
			  c += 0x40;
			  c1_allowed = true;
			  if (string_len)
				 string_len -= 1;
			  vt->parser.in_esc = false;
			} else {
				string_start = NULL;
				vt->parser.state = VT_NORMAL;
			}
		}

		switch(vt->parser.state) {
		case VT_CSI_LEADER:
			//Extract leader bytes 0x3c to 0x3f
			if (c >= 0x3c && c <= 0x3f) {
			  if (vt->parser.v.csi.leaderlen < CSI_LEADER_MAX-1)
				 vt->parser.v.csi.leader[vt->parser.v.csi.leaderlen++] = c;
			  break;
			}

			//else fallthrough
			vt->parser.v.csi.leader[vt->parser.v.csi.leaderlen] = 0;

			vt->parser.v.csi.argi = 0;
			vt->parser.v.csi.args[0] = CSI_ARG_MISSING;
			vt->parser.state = VT_CSI_ARGS;

			//fallthrough
		case VT_CSI_ARGS:
			//Numerical value of argument
			if (c >= '0' && c <= '9') {
				if (vt->parser.v.csi.args[vt->parser.v.csi.argi] == CSI_ARG_MISSING)
					vt->parser.v.csi.args[vt->parser.v.csi.argi] = 0;
				vt->parser.v.csi.args[vt->parser.v.csi.argi] *= 10;
				vt->parser.v.csi.args[vt->parser.v.csi.argi] += c - '0';
				break;
			}
			if (c == ':') {
				vt->parser.v.csi.args[vt->parser.v.csi.argi] |= CSI_ARG_FLAG_MORE;
				c = ';';
			}
			if (c == ';') {
				vt->parser.v.csi.argi++;
				vt->parser.v.csi.args[vt->parser.v.csi.argi] = CSI_ARG_MISSING;
				break;
			}

			//else fallthrough
			vt->parser.v.csi.argi++;
			vt->parser.intermedlen = 0;
			vt->parser.state = VT_CSI_INTERMED;
			//FALLTHROUGH
		case VT_CSI_INTERMED:
			if (is_intermed(c)) {
				if (vt->parser.intermedlen < INTERMED_MAX-1)
					vt->parser.intermed[vt->parser.intermedlen++] = c;
				break;
			} ei(c == 0x1b) {
				//ESC in CSI cancels
			} ei(c >= 0x40 && c <= 0x7e) {
				vt->parser.intermed[vt->parser.intermedlen] = 0;
				do_csi(vt, c);
			}
			//else was invalid CSI

			ENTER_NORMAL_STATE();
			break;

		case VT_OSC_COMMAND:
			//Numerical value of command
			if (c >= '0' && c <= '9') {
				if (vt->parser.v.osc.command == -1)
					vt->parser.v.osc.command = 0;
				else
					vt->parser.v.osc.command *= 10;
				vt->parser.v.osc.command += c - '0';
				break;
			}
			if (c == ';') {
				vt->parser.state = VT_OSC;
				string_start = bytes + pos + 1;
				break;
			}

			//else fallthrough
			string_start = bytes + pos;
			string_len   = 0;
			vt->parser.state = VT_OSC;
			goto string_state;

		case VT_DCS_COMMAND:
			if (vt->parser.v.dcs.commandlen < CSI_LEADER_MAX)
				vt->parser.v.dcs.command[vt->parser.v.dcs.commandlen++] = c;

			if (c >= 0x40 && c<= 0x7e) {
				string_start = bytes + pos + 1;
				vt->parser.state = DCS;
			}
			break;

	string_state:
		case VT_OSC:
		case VT_DCS:
		case VT_APC:
		case VT_PM:
		case VT_SOS:
			if (c == 0x07 || (c1_allowed && c == 0x9c)) {
				string_fragment(vt, string_start, string_len, true);
				ENTER_NORMAL_STATE();
			}
			break;

		case VT_NORMAL:
			if (vt->parser.in_esc) {
				if (is_intermed(c)) {
					if (vt->parser.intermedlen < INTERMED_MAX-1)
						vt->parser.intermed[vt->parser.intermedlen++] = c;
				} ei(c >= 0x30 && c < 0x7f) {
					do_escape(vt, c);
					vt->parser.in_esc = 0;
					ENTER_NORMAL_STATE();
				} else {
					DEBUG_LOG1("TODO: Unhandled byte %02x in Escape\n", c);
				}
				break;
			}
			if (c1_allowed && c >= 0x80 && c < 0xa0) {
				switch(c) {
				case 0x90: //DCS
					vt->parser.string_initial = true;
					vt->parser.v.dcs.commandlen = 0;
					ENTER_STATE(VT_DCS_COMMAND);
					break;
				case 0x98: //SOS
					vt->parser.string_initial = true;
					ENTER_STATE(VT_SOS);
					string_start = bytes + pos + 1;
					string_len = 0;
					break;
				case 0x9b: //CSI
					vt->parser.v.csi.leaderlen = 0;
					ENTER_STATE(VT_CSI_LEADER);
					break;
				case 0x9d: //OSC
					vt->parser.v.osc.command = -1;
					vt->parser.string_initial = true;
					string_start = bytes + pos + 1;
					ENTER_STATE(VT_OSC_COMMAND);
					break;
				case 0x9e: //PM
					vt->parser.string_initial = true;
					ENTER_STATE(VT_PM);
					string_start = bytes + pos + 1;
					string_len = 0;
					break;
				case 0x9f: //APC
					vt->parser.string_initial = true;
					ENTER_STATE(VT_APC);
					string_start = bytes + pos + 1;
					string_len = 0;
					break;
				default:
					do_control(vt, c);
					break;
				}
			} else {
				Unt eaten = 0;
				if (vt->parser.callbacks && vt->parser.callbacks->text)
					eaten = (*vt->parser.callbacks->text)(bytes + pos, len - pos, vt->parser.cbdata);

				if (!eaten) {
					DEBUG_LOG("libvterm: Text callback did not consume any input\n");
					//force it to make progress
					eaten = 1;
				}

				pos += (eaten - 1); //we'll ++ it again in a moment
			}
			break;
		}
	}

	if (string_start) {
		Unt string_len = bytes + pos - string_start;
		if (vt->parser.in_esc)
			string_len -= 1;
		string_fragment(vt, string_start, string_len, false);
	}

	return len;
}

private void
vterm_parser_set_callbacks(VTerm* vt, VTermParserCallbacks* callbacks, void* user) {
	vt->parser.callbacks = callbacks;
	vt->parser.cbdata = user;
}

//}}}
//{{{state

#define strneq(a,b,n) (strncmp(a,b,n)==0)

#if defined(DEBUG) && DEBUG > 1
# define DEBUG_GLYPH_COMBINE
#endif

private Boole on_resize(Short rows, Short cols, void *user);

//Some convenient wrappers to make callback functions easier

private void
statePutglyph(VTermState* state, Unt chars[], int width, VTermPos pos) {
	VTermGlyphInfo info;

	info.chars = chars;
	info.width = width;

	if (state->callbacks && state->callbacks->putglyph) {
		if ((*state->callbacks->putglyph)(&info, pos, state->cbdata))
			return;
	}

	DEBUG_LOG3("libvterm: Unhandled putglyph U+%04x at (%d,%d)\n", chars[0], pos.col, pos.row);
}

private void
updatecursor(VTermState* state, VTermPos* oldpos, Boole cancel_phantom) {
	if (state->pos.col == oldpos->col && state->pos.row == oldpos->row)
		return;

	if (cancel_phantom)
		state->at_phantom = 0;

	if (state->callbacks
		&& state->callbacks->movecursor
		&& ((*state->callbacks->movecursor)(
					state->pos, *oldpos, state->mode.cursor_visible, state->cbdata)
			)
	)
		return;
}

private void
stateErase(VTermState* state, VTermRect rect) {
	if (rect.end_col == state->cols) {
		//If we're erasing the final cells of any lines, cancel the continuation
		//marker on the subsequent line
		for(Short row = rect.start_row + 1; row < rect.end_row + 1 && row < state->rows; row++)
			state->lineinfo[row].continuation = 0;
	}

	if (state->callbacks && state->callbacks->erase
		  && (*state->callbacks->erase)(rect, state->cbdata)
	)
		return;
}

private VTermState*
vterm_state_new(VTerm* vt) {
	VTermState* state = vterm_allocator_malloc(vt, sizeof(VTermState));
	state->vt = vt;

	state->rows = vt->rows;
	state->cols = vt->cols;

	state->mouse_col     = 0;
	state->mouse_row     = 0;
	state->mouse_buttons = 0;

	state->callbacks = NULL;
	state->cbdata    = NULL;

	state->selection.callbacks = NULL;
	state->selection.user      = NULL;
	state->selection.buffer    = NULL;

	vterm_state_newpen(state);

	state->combine_chars_size = 16;
	state->combine_chars = vterm_allocator_malloc(
			state->vt, state->combine_chars_size * sizeof(state->combine_chars[0])
	);

	state->tabstops = vterm_allocator_malloc(state->vt, (state->cols + 7) / 8);

	state->lineinfos[BUFIDX_PRIMARY]   =
		vterm_allocator_malloc(state->vt, state->rows * sizeof(VTermLineInfo));
	//TODO: Make an 'enable' function
	state->lineinfos[BUFIDX_ALTSCREEN] =
		vterm_allocator_malloc(state->vt, state->rows * sizeof(VTermLineInfo));
	state->lineinfo = state->lineinfos[BUFIDX_PRIMARY];

	return state;
}

private void
vterm_state_free(VTermState *state) {
	vterm_allocator_free(state->vt, state->tabstops);
	vterm_allocator_free(state->vt, state->lineinfos[BUFIDX_PRIMARY]);
	if (state->lineinfos[BUFIDX_ALTSCREEN])
		vterm_allocator_free(state->vt, state->lineinfos[BUFIDX_ALTSCREEN]);
	vterm_allocator_free(state->vt, state->combine_chars);
	vterm_allocator_free(state->vt, state);
}

//Scroll (downward rightward) but not by more than the dimensions of  "rect"
private void
scroll(VTermState* state, VTermRect rect, int downward, int rightward) {
	if (downward == 0 && rightward == 0)
		return;

	int rows = rect.end_row - rect.start_row;
	if (downward > rows)
		downward = rows;
	ei(downward < -rows)
		downward = -rows;

	int cols = rect.end_col - rect.start_col;
	if (rightward > cols)
		rightward = cols;
	ei(rightward < -cols)
		rightward = -cols;

	//Update lineinfo if full line
	if (rect.start_col == 0 && rect.end_col == state->cols && rightward == 0) {
		int height = rect.end_row - rect.start_row - abs(downward);
		VTermLineInfo zeroLineInfo = {0x0};

		if (downward > 0) {
			memmove(state->lineinfo + rect.start_row,
					  state->lineinfo + rect.start_row + downward,
					  height * sizeof(state->lineinfo[0])
			);
			for (int row = rect.end_row - downward; row < rect.end_row; row++)
				state->lineinfo[row] = zeroLineInfo;
		} else {
			memmove(state->lineinfo + rect.start_row - downward,
					  state->lineinfo + rect.start_row,
					  height * sizeof(state->lineinfo[0]));
			for (int row = rect.start_row; row < rect.start_row - downward; row++)
				state->lineinfo[row] = zeroLineInfo;
		}
	}

	if (state->callbacks && state->callbacks->scrollrect
		 && (*state->callbacks->scrollrect)(rect, downward, rightward, state->cbdata)
	)
		return;

	if (state->callbacks) {
		vterm_scroll_rect(
			rect, downward, rightward, state->callbacks->moverect, state->callbacks->erase, state->cbdata
		);
	}
}

private void
linefeed(VTermState* state) {
	if (state->pos.row == SCROLLREGION_BOTTOM(state) - 1) {
		VTermRect rect;
		rect.start_row = state->scrollregion_top;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = SCROLLREGION_LEFT(state);
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 1, 0);
	} ei(state->pos.row < state->rows-1)
		state->pos.row++;
}

private void
grow_combine_buffer(VTermState* state) {
  Unt  new_size = state->combine_chars_size * 2;
  Arr(Unt) new_chars = vterm_allocator_malloc(state->vt, new_size * sizeof(new_chars[0]));

  memcpy(new_chars, state->combine_chars, state->combine_chars_size * sizeof(new_chars[0]));

  vterm_allocator_free(state->vt, state->combine_chars);

  state->combine_chars = new_chars;
  state->combine_chars_size = new_size;
}

private void
set_col_tabstop(VTermState *state, int col) {
	unsigned char mask = 1 << (col & 7);
	state->tabstops[col >> 3] |= mask;
}

private void
clear_col_tabstop(VTermState* state, int col) {
	unsigned char mask = 1 << (col & 7);
	state->tabstops[col >> 3] &= ~mask;
}

private int
is_col_tabstop(VTermState* state, int col) {
	Byte mask = 1 << (col & 7);
	return state->tabstops[col >> 3] & mask;
}

private int
is_cursor_in_scrollregion(VTermState* state) {
	if (state->pos.row < state->scrollregion_top || state->pos.row >= SCROLLREGION_BOTTOM(state)
	 || state->pos.col < SCROLLREGION_LEFT(state) || state->pos.col >= SCROLLREGION_RIGHT(state)
	)
		return 0;
	else
		return 1;
}

private void
tab(VTermState* state, int count, int direction) {
	while(count > 0) {
		if (direction > 0) {
			if (state->pos.col >= THISROWWIDTH(state)-1)
				return;

			state->pos.col++;
		} ei(direction < 0) {
			if (state->pos.col < 1)
				return;

			state->pos.col--;
		}

		if (is_col_tabstop(state, state->pos.col))
			count--;
	}
}

private void
set_lineinfo(VTermState* state, int row, Boole force) {
	VTermLineInfo info = state->lineinfo[row];
	if ((state->callbacks
			&& state->callbacks->setlineinfo
			&& (*state->callbacks->setlineinfo)(row, &info, state->lineinfo + row, state->cbdata))
		 || force
	)
		state->lineinfo[row] = info;
}

private int
on_text(S, Unt, void* user) {
	VTermState* state = user;
	int npoints = 0;
	Unt eaten = 0;
	int i = 0;

	VTermPos oldpos = state->pos;

	//We'll have at most len codepoints, plus one from a previous incomplete sequence.
	Unt *codepoints = (Unt*)(state->vt->tmpbuffer);

	//There's a chance UTF-8 hasn't found enough bytes yet for even a single codepoint
	if (!npoints) {
		return (int)eaten;
	}

	if (state->gsingle_set && npoints)
		state->gsingle_set = 0;

	//This is a combining char. that needs to be merged with the previous glyph output
	if (vterm_unicode_is_combining(codepoints[i])) {
		//See if the cursor has moved since
		if (state->pos.row == state->combine_pos.row
			 && state->pos.col == state->combine_pos.col + state->combine_width
		) {
#ifdef DEBUG_GLYPH_COMBINE
			int printpos;
			printf("DEBUG: COMBINING SPLIT GLYPH of chars {");
			for(printpos = 0; state->combine_chars[printpos]; printpos++)
				printf("U+%04x ", state->combine_chars[printpos]);
			printf("} + {");
#endif

			//Find where we need to append these combining chars
			int saved_i = 0;
			while(state->combine_chars[saved_i])
				saved_i++;

			//Add extra ones
			while(i < npoints && vterm_unicode_is_combining(codepoints[i])) {
				if (saved_i >= (int)state->combine_chars_size)
					grow_combine_buffer(state);
				state->combine_chars[saved_i++] = codepoints[i++];
			}
			if (saved_i >= (int)state->combine_chars_size)
				grow_combine_buffer(state);
			state->combine_chars[saved_i] = 0;

#ifdef DEBUG_GLYPH_COMBINE
			for(; state->combine_chars[printpos]; printpos++)
			  printf("U+%04x ", state->combine_chars[printpos]);
			printf("}\n");
#endif

			//Now render it
			statePutglyph(state, state->combine_chars, state->combine_width, state->combine_pos);
		} else {
			DEBUG_LOG("libvterm: TODO: Skip over split char+combining\n");
		}
	}

	for(; i < npoints; i++) {
		//Try to find combining characters following this
		int glyph_starts = i;
		int glyph_ends;
		int width = 0;

		for(glyph_ends = i + 1;
			(glyph_ends < npoints) && (glyph_ends < glyph_starts + MAX_COMBINED_SYMBOLS);
			glyph_ends++
		) {
			if (!vterm_unicode_is_combining(codepoints[glyph_ends]))
				break;
		}

		Arr(Unt) chars = vterm_allocator_malloc(state->vt, (MAX_COMBINED_SYMBOLS + 1) * 4);

		for( ; i < glyph_ends; i++) {
			int this_width;
			if (vterm_get_special_pty_type() == 2) {
				state->vt->in_backspace -= (state->vt->in_backspace > 0) ? 1 : 0;
				if (state->vt->in_backspace == 1)
					codepoints[i] = 0; //codepoints under this condition must be 0
			}
			chars[i - glyph_starts] = codepoints[i];
			this_width = vterm_unicode_width(codepoints[i]);
#ifdef DEBUG
			if (this_width < 0) {
				fprintf(stderr, "Text with negative-width codepoint U+%04x\n", codepoints[i]);
				abort();
			}
#endif
			if (i == glyph_starts || this_width > width)
				width = this_width;  //TODO: should be += ?
		}

		while(i < npoints && vterm_unicode_is_combining(codepoints[i]))
			i++;

		chars[glyph_ends - glyph_starts] = 0;
		i--;

#ifdef DEBUG_GLYPH_COMBINE
		int printpos;
		printf("DEBUG: COMBINED GLYPH of %d chars {", glyph_ends - glyph_starts);
	for(printpos = 0; printpos < glyph_ends - glyph_starts; printpos++)
			printf("U+%04x ", chars[printpos]);
		printf("}, onscreen width %d\n", width);
#endif

	if (state->at_phantom || state->pos.col + width > (int)THISROWWIDTH(state)) {
		linefeed(state);
		state->pos.col = 0;
		state->at_phantom = 0;
		state->lineinfo[state->pos.row].continuation = 1;
	}

	if (state->mode.insert) {
		//TODO: This will be a little inefficient for large bodies of text, as
		//it'll have to 'ICH' effectively before every glyph. We should scan
		//ahead and ICH as many times as required
		VTermRect rect;
		rect.start_row = state->pos.row;
		rect.end_row   = state->pos.row + 1;
		rect.start_col = state->pos.col;
		rect.end_col   = THISROWWIDTH(state);
		scroll(state, rect, 0, -1);
	}

	statePutglyph(state, chars, width, state->pos);

	if (i == npoints - 1) {
		//End of the buffer. Save the chars in case we have to combine with more on the next call
		int save_i;
		for(save_i = 0; chars[save_i]; save_i++) {
			if (save_i >= (int)state->combine_chars_size)
				grow_combine_buffer(state);
			state->combine_chars[save_i] = chars[save_i];
		}
		if (save_i >= (int)state->combine_chars_size)
			grow_combine_buffer(state);
		state->combine_chars[save_i] = 0;
		state->combine_width = width;
		state->combine_pos = state->pos;
	}

	if (state->pos.col + width >= (int)THISROWWIDTH(state)) {
		if (state->mode.autowrap)
			state->at_phantom = 1;
		} else {
			state->pos.col += width;
		}
		vterm_allocator_free(state->vt, chars);
	}

	updatecursor(state, &oldpos, false);

#ifdef DEBUG
	if (state->pos.row < 0 || state->pos.row >= state->rows ||
		 state->pos.col < 0 || state->pos.col >= state->cols) {
		fprintf(stderr, "Position out of bounds after text: (%d,%d)\n",
		  state->pos.row, state->pos.col);
		abort();
	}
#endif

	return (int)eaten;
}

private int
on_control(unsigned char control, void *user) {
	VTermState* state = user;

	VTermPos oldpos = state->pos;

	ScreenCell cell;

	//Preparing to see the leading byte
	VTermPos leadpos = state->pos;
	leadpos.col -= (leadpos.col >= 2 ? 2 : 0);

	switch(control) {
	case 0x08: //BS - ECMA-48 8.3.5
		if (state->pos.col > 0)
			state->pos.col--;
		if (vterm_get_special_pty_type() == 2) {
			//In 2 cell letters, go back 2 cells
			vterm_screen_get_cell(state->vt->screen, leadpos, OUT &cell);
			if (vterm_unicode_width(cell.chars[0]) == 2)
				state->pos.col--;
		 }
		 break;

	case 0x09: //HT - ECMA-48 8.3.60
		tab(state, 1, +1);
		break;

	case 0x0a: //LF - ECMA-48 8.3.74
	case 0x0b: //VT
	case 0x0c: //FF
		linefeed(state);
		if (state->mode.newline)
			state->pos.col = 0;
		break;

	case 0x0d: //CR - ECMA-48 8.3.15
		state->pos.col = 0;
		break;

	case 0x0e: //LS1 - ECMA-48 8.3.76
		state->gl_set = 1;
		break;

	case 0x0f: //LS0 - ECMA-48 8.3.75
		state->gl_set = 0;
		break;

	case 0x84: //IND - DEPRECATED but implemented for completeness
		linefeed(state);
		break;

	case 0x85: //NEL - ECMA-48 8.3.86
		linefeed(state);
		state->pos.col = 0;
		break;

	case 0x88: //HTS - ECMA-48 8.3.62
		set_col_tabstop(state, state->pos.col);
		break;

	case 0x8d: //RI - ECMA-48 8.3.104
		if (state->pos.row == state->scrollregion_top) {
			VTermRect rect;
			rect.start_row = state->scrollregion_top;
			rect.end_row   = SCROLLREGION_BOTTOM(state);
			rect.start_col = SCROLLREGION_LEFT(state);
			rect.end_col   = SCROLLREGION_RIGHT(state);

			scroll(state, rect, -1, 0);
		} ei(state->pos.row > 0)
			state->pos.row--;
		break;

	case 0x8e: //SS2 - ECMA-48 8.3.141
		state->gsingle_set = 2;
		break;

	case 0x8f: //SS3 - ECMA-48 8.3.142
		state->gsingle_set = 3;
		break;

	default:
		if (state->fallbacks && state->fallbacks->control
				&& (*state->fallbacks->control)(control, state->fbdata)
		)
			return 1;

		return 0;
	}

	updatecursor(state, &oldpos, true);

#ifdef DEBUG
	if (state->pos.row < 0 || state->pos.row >= state->rows
			|| state->pos.col < 0 || state->pos.col >= state->cols
	) {
		fprintf(stderr, "Position out of bounds after Ctrl %02x: (%d,%d)\n",
			control, state->pos.row, state->pos.col);
		abort();
	}
#endif

	return 1;
}

private int
settermprop_bool(VTermState *state, VTermProp prop, int v) {
	VTermValue val;
	val.boolean = v;
	return vterm_state_set_termprop(state, prop, &val);
}

private int
settermprop_int(VTermState *state, VTermProp prop, int v) {
	VTermValue val;
	val.number = v;
	return vterm_state_set_termprop(state, prop, &val);
}

private int
settermprop_string(VTermState *state, VTermProp prop, VTermStringFragment frag) {
	VTermValue val;

	val.string = frag;
	return vterm_state_set_termprop(state, prop, &val);
}

private void
savecursor(VTermState* state, int save) {
	if (save) {
		state->saved.pos = state->pos;
		state->saved.mode.cursor_visible = state->mode.cursor_visible;
		state->saved.mode.cursor_blink   = state->mode.cursor_blink;
		state->saved.mode.cursor_shape   = state->mode.cursor_shape;

		vterm_state_savepen(state, 1);
	} else {
		VTermPos oldpos = state->pos;

		state->pos = state->saved.pos;

		settermprop_bool(state, VTERM_PROP_CURSORVISIBLE, state->saved.mode.cursor_visible);
		settermprop_bool(state, VTERM_PROP_CURSORBLINK,   state->saved.mode.cursor_blink);
		settermprop_int (state, VTERM_PROP_CURSORSHAPE,   state->saved.mode.cursor_shape);

		vterm_state_savepen(state, 0);

		updatecursor(state, &oldpos, true);
	}
}

private int
on_escape(Arr(Byte) bytes, Unt len, void* user) {
	VTermState *state = user;

	//Easier to decode this from the first byte, even though the final byte terminates it
	switch(bytes[0]) {
	case ' ':
		if (len != 2)
			return 0;

		switch(bytes[1]) {
		case 'F': //S7C1T
			break;

		case 'G': //S8C1T
			break;

		default:
			return 0;
		}
		return 2;

	case '#':
		if (len != 2)
			return 0;

		switch(bytes[1]) {
		case '3': //DECDHL top
			if (state->mode.leftrightmargin)
				break;
			set_lineinfo(state, state->pos.row, false);
			break;

		case '4': //DECDHL bottom
			if (state->mode.leftrightmargin)
				break;
			set_lineinfo(state, state->pos.row, false);
			break;

		case '5': //DECSWL
			if (state->mode.leftrightmargin)
				 break;
			set_lineinfo(state, state->pos.row, false);
			break;

		case '6': //DECDWL
			if (state->mode.leftrightmargin)
			  break;
			set_lineinfo(state, state->pos.row, false);
			break;

		case '8': {//DECALN
			VTermPos pos;
			uint32_t eGlyph[] = { 'E', 0 };
			for(pos.row = 0; pos.row < state->rows; pos.row++) {
				for(pos.col = 0; pos.col < ROWWIDTH(state, pos.row); pos.col++)
					statePutglyph(state, eGlyph, 1, pos);
			}
			break;
		}

		default:
			return 0;
		}
		return 2;

	case '(':
	case ')':
	case '*':
	case '+': //SCS
		if (len != 2)
			return 0;
		return 2;

	case '7': //DECSC
		savecursor(state, 1);
		return 1;

	case '8': //DECRC
		savecursor(state, 0);
		return 1;

	case '<': //Ignored by VT100. Used in VT52 mode to switch up to VT100
		return 1;

	case '=': //DECKPAM
		state->mode.keypad = 1;
		return 1;

	case '>': //DECKPNM
		state->mode.keypad = 0;
		return 1;

	case 'c': { //RIS - ECMA-48 8.3.105
		VTermPos oldpos = state->pos;
		vterm_state_reset(state, 1);
		if (state->callbacks && state->callbacks->movecursor)
			(*state->callbacks->movecursor)(
					state->pos, oldpos, state->mode.cursor_visible, state->cbdata
			);
		return 1;
	}

	case 'n': //LS2 - ECMA-48 8.3.78
		state->gl_set = 2;
		return 1;

	case 'o': //LS3 - ECMA-48 8.3.80
		state->gl_set = 3;
		return 1;

	case '~': //LS1R - ECMA-48 8.3.77
		state->gr_set = 1;
		return 1;

	case '}': //LS2R - ECMA-48 8.3.79
		state->gr_set = 2;
		return 1;

	case '|': //LS3R - ECMA-48 8.3.81
		state->gr_set = 3;
		return 1;

	default:
		return 0;
	}
}

private void
set_mode(VTermState* state, int num, int val) {
	switch(num) {
	case 4: //IRM - ECMA-48 7.2.10
		state->mode.insert = val;
		break;

	case 20: //LNM - ANSI X3.4-1977
		state->mode.newline = val;
		break;

	default:
		DEBUG_LOG1("libvterm: Unknown mode %d\n", num);
		return;
	}
}

private void
request_dec_mode(VTermState* state, int num) {
  int reply;

	switch(num) {
	case 1:
		reply = state->mode.cursor;
		break;
	case 5:
		reply = state->mode.screen;
		break;
	case 6:
		reply = state->mode.origin;
		break;
	case 7:
	  reply = state->mode.autowrap;
	  break;
	case 12:
	  reply = state->mode.cursor_blink;
	  break;
	case 25:
	  reply = state->mode.cursor_visible;
	  break;
	case 69:
	  reply = state->mode.leftrightmargin;
	  break;
	case 1000:
		reply = state->mouse_flags == MOUSE_WANT_CLICK;
		break;
	case 1002:
		reply = state->mouse_flags == (MOUSE_WANT_CLICK|MOUSE_WANT_DRAG);
		break;

	case 1003:
		reply = state->mouse_flags == (MOUSE_WANT_CLICK|MOUSE_WANT_MOVE);
		break;

	case 1004:
		reply = state->mode.report_focus;
		break;

	case 1005:
		break;

	case 1006:
		reply = true;
		break;

	case 1015: break;

	case 1047:
		reply = state->mode.alt_screen;
		break;

	case 2004:
		reply = state->mode.bracketpaste;
		break;

	default:
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "?%d;%d$y", num, 0);
		return;
	}

	vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "?%d;%d$y", num, reply ? 1 : 2);
}

private int
on_csi(
	S leader,
	long args[],
	int argcount,
	S intermed,
	Byte command,
	void *user
) {
	VTermState *state = user;
	int leader_byte = 0;
	int intermed_byte = 0;
	Boole cancel_phantom = true;
	VTermPos oldpos = state->pos;
	int handled = 1;

	//Some temporaries for later code
	int count, val;
	Unt row, col;
	VTermRect rect;

	if (leader && leader[0]) {
		if (leader[1]) //longer than 1 char
			return 0;

		switch(leader[0]) {
		case '?':
		case '>':
			leader_byte = leader[0];
			break;
		default:
			return 0;
		}
	}

	if (intermed && intermed[0]) {
		if (intermed[1]) //longer than 1 char
			return 0;

		switch(intermed[0]) {
		case ' ':
		case '!':
		case '"':
		case '$':
		case '\'':
			intermed_byte = intermed[0];
			break;
		default:
			return 0;
		}
	}

	oldpos = state->pos;

#define LBOUND(v,min) if ((v) < (min)) (v) = (min)
#define UBOUND(v,max) if ((v) > (max)) (v) = (max)

#define LEADER(l,b) ((l << 8) | b)
#define INTERMED(i,b) ((i << 16) | b)

	switch(intermed_byte << 16 | leader_byte << 8 | command) {
	case 0x40: //ICH - ECMA-48 8.3.64
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->pos.row;
		rect.end_row   = state->pos.row + 1;
		rect.start_col = state->pos.col;
		if (state->mode.leftrightmargin)
			rect.end_col = SCROLLREGION_RIGHT(state);
		else
			rect.end_col = THISROWWIDTH(state);

		scroll(state, rect, 0, -count);

		break;

	case 0x41: //CUU - ECMA-48 8.3.22
		count = CSI_ARG_COUNT(args[0]);
		state->pos.row -= count;
		state->at_phantom = 0;
		break;

	case 0x42: //CUD - ECMA-48 8.3.19
		count = CSI_ARG_COUNT(args[0]);
		state->pos.row += count;
		state->at_phantom = 0;
		break;

	case 0x43: //CUF - ECMA-48 8.3.20
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col += count;
		state->at_phantom = 0;
		break;

	case 0x44: //CUB - ECMA-48 8.3.18
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col -= count;
		state->at_phantom = 0;
		break;

	case 0x45: //CNL - ECMA-48 8.3.12
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col = 0;
		state->pos.row += count;
		state->at_phantom = 0;
		break;

	case 0x46: //CPL - ECMA-48 8.3.13
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col = 0;
		state->pos.row -= count;
		state->at_phantom = 0;
		break;

	case 0x47: //CHA - ECMA-48 8.3.9
		val = CSI_ARG_OR(args[0], 1);
		state->pos.col = val-1;
		state->at_phantom = 0;
		break;

	case 0x48: //CUP - ECMA-48 8.3.21
		row = CSI_ARG_OR(args[0], 1);
		col = argcount < 2 || CSI_ARG_IS_MISSING(args[1]) ? 1 : CSI_ARG(args[1]);
		//zero-based
		if (vterm_get_special_pty_type() == 2) {
			//Fix a sequence that is not correct right now
			if (state->pos.row == row - 1) {
				Unt ptr = 0;
				for(Unt cnt = 0; cnt < col - 1; ++cnt) {
					VTermPos p;
					ScreenCell c0, c1;
					p.row = row - 1;
					p.col = ptr;
					vterm_screen_get_cell(state->vt->screen, p, OUT &c0);
					p.col++;
					vterm_screen_get_cell(state->vt->screen, p, OUT &c1);
					Unt diff = (c1.chars[0] == UNT)          //double cell?
						? ((vterm_unicode_is_ambiguous(c0.chars[0]))    //is ambiguous?
						   ? vterm_unicode_width(0x00a1)
						   : 1)          //&ambiwidth
						: 1;
					ptr += diff;
				}
				col = ptr + 1;
			}
		}
		state->pos.row = row-1;
		state->pos.col = col-1;
		if (state->mode.origin) {
			state->pos.row += state->scrollregion_top;
			state->pos.col += SCROLLREGION_LEFT(state);
		}
		state->at_phantom = 0;
		break;

	case 0x49: //CHT - ECMA-48 8.3.10
		count = CSI_ARG_COUNT(args[0]);
		tab(state, count, +1);
		break;

	case 0x4a: //ED - ECMA-48 8.3.39
	case LEADER('?', 0x4a): //DECSED - Selective Erase in Display
		switch(CSI_ARG(args[0])) {
		case CSI_ARG_MISSING:
		case 0:
			rect.start_row = state->pos.row; rect.end_row = state->pos.row + 1;
			rect.start_col = state->pos.col; rect.end_col = state->cols;
			if (rect.end_col > rect.start_col)
				stateErase(state, rect);

			rect.start_row = state->pos.row + 1; rect.end_row = state->rows;
			rect.start_col = 0;
			for (row = rect.start_row; row < rect.end_row; row++)
				set_lineinfo(state, row, true);
			if (rect.end_row > rect.start_row)
				stateErase(state, rect);
			break;

	 case 1:
		rect.start_row = 0; rect.end_row = state->pos.row;
		rect.start_col = 0; rect.end_col = state->cols;
		for(row = rect.start_row; row < rect.end_row; row++)
			set_lineinfo(state, row, true);
		if (rect.end_col > rect.start_col)
			stateErase(state, rect);

		rect.start_row = state->pos.row; rect.end_row = state->pos.row + 1;
		rect.end_col = state->pos.col + 1;
		if (rect.end_row > rect.start_row)
			stateErase(state, rect);
		break;

	 case 2:
		rect.start_row = 0; rect.end_row = state->rows;
		rect.start_col = 0; rect.end_col = state->cols;
		for (row = rect.start_row; row < rect.end_row; row++)
			set_lineinfo(state, row, true);
		stateErase(state, rect);
		break;

		case 3:
			if (state->callbacks && state->callbacks->sb_clear
					&& (*state->callbacks->sb_clear)(state->cbdata))
				 return 1;
			break;
		}
		break;

	case 0x4b: //EL - ECMA-48 8.3.41
	case LEADER('?', 0x4b): //DECSEL - Selective Erase in Line
		rect.start_row = state->pos.row;
		rect.end_row   = state->pos.row + 1;

		switch(CSI_ARG(args[0])) {
		case CSI_ARG_MISSING:
		case 0:
			rect.start_col = state->pos.col; rect.end_col = THISROWWIDTH(state); break;
		case 1:
			rect.start_col = 0; rect.end_col = state->pos.col + 1; break;
		case 2:
			rect.start_col = 0; rect.end_col = THISROWWIDTH(state); break;
		default:
		  return 0;
		}

		if (rect.end_col > rect.start_col)
			stateErase(state, rect);

		break;

	case 0x4c: //IL - ECMA-48 8.3.67
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->pos.row;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = SCROLLREGION_LEFT(state);
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, -count, 0);

		break;

	case 0x4d: //DL - ECMA-48 8.3.32
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->pos.row;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = SCROLLREGION_LEFT(state);
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, count, 0);

		break;

	case 0x50: //DCH - ECMA-48 8.3.26
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->pos.row;
		rect.end_row   = state->pos.row + 1;
		rect.start_col = state->pos.col;
		if (state->mode.leftrightmargin)
			rect.end_col = SCROLLREGION_RIGHT(state);
		else
			rect.end_col = THISROWWIDTH(state);

		scroll(state, rect, 0, count);

		break;

	case 0x53: //SU - ECMA-48 8.3.147
		count = CSI_ARG_COUNT(args[0]);

		rect.start_row = state->scrollregion_top;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = SCROLLREGION_LEFT(state);
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, count, 0);

		break;

	case 0x54: //SD - ECMA-48 8.3.113
		count = CSI_ARG_COUNT(args[0]);

		rect.start_row = state->scrollregion_top;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = SCROLLREGION_LEFT(state);
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, -count, 0);

		break;

	case 0x58: //ECH - ECMA-48 8.3.38
		count = CSI_ARG_COUNT(args[0]);

		rect.start_row = state->pos.row;
		rect.end_row   = state->pos.row + 1;
		rect.start_col = state->pos.col;
		rect.end_col   = state->pos.col + count;
		UBOUND(rect.end_col, THISROWWIDTH(state));

		stateErase(state, rect);
		break;

	case 0x5a: //CBT - ECMA-48 8.3.7
		count = CSI_ARG_COUNT(args[0]);
		tab(state, count, -1);
		break;

	case 0x60: //HPA - ECMA-48 8.3.57
		col = CSI_ARG_OR(args[0], 1);
		state->pos.col = col-1;
		state->at_phantom = 0;
		break;

	case 0x61: //HPR - ECMA-48 8.3.59
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col += count;
		state->at_phantom = 0;
		break;

	case 0x62: { //REP - ECMA-48 8.3.103
		const Unt row_width = THISROWWIDTH(state);
		count = CSI_ARG_COUNT(args[0]);
		col = state->pos.col + count;
		UBOUND(col, row_width);
		while (state->pos.col < col) {
			statePutglyph(state, state->combine_chars, state->combine_width, state->pos);
			state->pos.col += state->combine_width;
		}
		if (state->pos.col + state->combine_width >= (int)row_width && state->mode.autowrap) {
			state->at_phantom = 1;
			cancel_phantom = false;
		}
		break;
	}

	case 0x63: //DA - ECMA-48 8.3.24
		val = CSI_ARG_OR(args[0], 0);
		if (val == 0)
		  //DEC VT100 response
		  vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "?1;2c");
		break;

	case LEADER('>', 0x63): //DEC secondary Device Attributes
		//This returns xterm version number 100.
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, ">%d;%d;%dc", 0, 100, 0);
		break;

	case 0x64: //VPA - ECMA-48 8.3.158
		row = CSI_ARG_OR(args[0], 1);
		state->pos.row = row-1;
		if (state->mode.origin)
			state->pos.row += state->scrollregion_top;
		state->at_phantom = 0;
		break;

	case 0x65: //VPR - ECMA-48 8.3.160
		count = CSI_ARG_COUNT(args[0]);
		state->pos.row += count;
		state->at_phantom = 0;
		break;

	case 0x66: //HVP - ECMA-48 8.3.63
		row = CSI_ARG_OR(args[0], 1);
		col = argcount < 2 || CSI_ARG_IS_MISSING(args[1]) ? 1 : CSI_ARG(args[1]);
		//zero-based
		state->pos.row = row-1;
		state->pos.col = col-1;
		if (state->mode.origin) {
			state->pos.row += state->scrollregion_top;
			state->pos.col += SCROLLREGION_LEFT(state);
		}
		state->at_phantom = 0;
		break;

	case 0x67: //TBC - ECMA-48 8.3.154
		val = CSI_ARG_OR(args[0], 0);

		switch(val) {
		case 0:
			clear_col_tabstop(state, state->pos.col);
			break;
		case 3:
		case 5:
			for(Unt col = 0; col < state->cols; col++)
				clear_col_tabstop(state, col);
			break;
		case 1:
		case 2:
		case 4:
			break;
			//TODO: 1, 2 and 4 aren't meaningful yet without line tab stops
		default:
			return 0;
		}
		break;

	case 0x68: //SM - ECMA-48 8.3.125
		if (!CSI_ARG_IS_MISSING(args[0]))
			set_mode(state, CSI_ARG(args[0]), 1);
		break;

	case LEADER('?', 0x68): //DEC private mode set
		break;

	case 0x6a: //HPB - ECMA-48 8.3.58
		count = CSI_ARG_COUNT(args[0]);
		state->pos.col -= count;
		state->at_phantom = 0;
		break;

	case 0x6b: //VPB - ECMA-48 8.3.159
		count = CSI_ARG_COUNT(args[0]);
		state->pos.row -= count;
		state->at_phantom = 0;
		break;

	case 0x6c: //RM - ECMA-48 8.3.106
		if (!CSI_ARG_IS_MISSING(args[0]))
			set_mode(state, CSI_ARG(args[0]), 0);
		break;

	case LEADER('?', 0x6c): //DEC private mode reset
		break;

	case 0x6d: //SGR - ECMA-48 8.3.117
		vterm_state_setpen(state, args, argcount);
		break;

	case LEADER('?', 0x6d): //DECSGR and XTQMODKEYS
		//CSI ? 4 m  XTQMODKEYS: request modifyOtherKeys level
		if (argcount == 1 && CSI_ARG(args[0]) == 4) {
			vterm_push_output_sprintf_ctrl(
					state->vt, C1_CSI, ">4;%dm", state->mode.modify_other_keys ? 2 : 0
			);
			break;
		}

		//No actual DEC terminal recognized these, but some printers did. These
		//are alternative ways to request subscript/superscript/off
		for(int argi = 0; argi < argcount; argi++) {
			long arg;
			switch(arg = CSI_ARG(args[argi])) {
			case 4: //Superscript on
				arg = 73;
				vterm_state_setpen(state, &arg, 1);
				break;
			case 5: //Subscript on
				arg = 74;
				vterm_state_setpen(state, &arg, 1);
				break;
			case 24: //Super+subscript off
				arg = 75;
				vterm_state_setpen(state, &arg, 1);
				break;
			}
		}
		break;

	case LEADER('>', 0x6d): //CSI > 4 ; Pv m   xterm resource modifyOtherKeys
		if (argcount == 2 && CSI_ARG(args[0]) == 4) {
			//can't have both modify_other_keys and kitty_keyboard
			state->mode.kitty_keyboard = 0;
			state->mode.modify_other_keys = CSI_ARG(args[1]) == 2;
		}
		break;

	case LEADER('>', 0x75): //CSI > 1 u  enable kitty keyboard protocol
		if (argcount == 1 && CSI_ARG(args[0]) == 1) {
			//can't have both modify_other_keys and kitty_keyboard
			state->mode.modify_other_keys = 0;

			state->mode.kitty_keyboard = 1;
		}
		break;

	case LEADER('<', 0x75): //CSI < u  disable kitty keyboard protocol
		if (argcount <= 1)
			state->mode.kitty_keyboard = 0;
		break;

	case LEADER('?', 0x75): //CSI ? u  request kitty keyboard protocol state
		if (argcount <= 1)
			//TODO: this only uses the values zero and one. The protocol specifies
			//more values, the progressive enhancement flags.
			vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "?%du",
						     state->mode.kitty_keyboard);
		break;

	case 0x6e: //DSR - ECMA-48 8.3.35
	case LEADER('?', 0x6e): { //DECDSR
		val = CSI_ARG_OR(args[0], 0);

		char *qmark = (leader_byte == '?') ? "?" : "";

		switch(val) {
		case 0: case 1: case 2: case 3: case 4:
			//ignore - these are replies
			break;
		case 5:
			vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "%s0n", qmark);
			break;
		case 6: //CPR - cursor position report
			vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "%s%d;%dR", qmark, state->pos.row + 1, state->pos.col + 1);
			break;
		}
		break;
		}


	case INTERMED('!', 0x70): //DECSTR - DEC soft terminal reset
		vterm_state_reset(state, 0);
		break;

	case LEADER('?', INTERMED('$', 0x70)):
		request_dec_mode(state, CSI_ARG(args[0]));
		break;

	case INTERMED(' ', 0x71): //DECSCUSR - DEC set cursor shape
		val = CSI_ARG_OR(args[0], 1);

		switch(val) {
		case 0: case 1:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 1);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_BLOCK);
			break;
		case 2:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 0);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_BLOCK);
			break;
		case 3:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 1);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_UNDERLINE);
			break;
		case 4:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 0);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_UNDERLINE);
			break;
		case 5:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 1);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_BAR_LEFT);
			break;
		case 6:
			settermprop_bool(state, VTERM_PROP_CURSORBLINK, 0);
			settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_BAR_LEFT);
			break;
		}

		break;

	case 0x72: //DECSTBM - DEC custom
		state->scrollregion_top = CSI_ARG_OR(args[0], 1) - 1;
		state->scrollregion_bottom = argcount < 2 || CSI_ARG_IS_MISSING(args[1])
				? UNT : CSI_ARG(args[1]);
		UBOUND(state->scrollregion_top, state->rows);
		if (state->scrollregion_top == 0 && state->scrollregion_bottom == state->rows)
			state->scrollregion_bottom = UNT;
		else
			UBOUND(state->scrollregion_bottom, state->rows);

		if (SCROLLREGION_BOTTOM(state) <= state->scrollregion_top) {
			//Invalid
			state->scrollregion_top    = 0;
			state->scrollregion_bottom = UNT;
		}

		//Setting the scrolling region restores the cursor to the home position
		state->pos.row = 0;
		state->pos.col = 0;
		if (state->mode.origin) {
		  state->pos.row += state->scrollregion_top;
		  state->pos.col += SCROLLREGION_LEFT(state);
		}

		break;

	case 0x73: //DECSLRM - DEC custom
		//Always allow setting these margins, just they won't take effect without DECVSSM
		state->scrollregion_left = CSI_ARG_OR(args[0], 1) - 1;
		state->scrollregion_right = argcount < 2 || CSI_ARG_IS_MISSING(args[1])
			? -1 : CSI_ARG(args[1]);
		UBOUND(state->scrollregion_left, state->cols);
		if (state->scrollregion_left == 0 && state->scrollregion_right == state->cols)
			state->scrollregion_right = UNT;
		else
			UBOUND(state->scrollregion_right, state->cols);

		if (state->scrollregion_right < UNT && state->scrollregion_right <= state->scrollregion_left
		) {
			//Invalid
			state->scrollregion_left  = 0;
			state->scrollregion_right = UNT;
		}

		//Setting the scrolling region restores the cursor to the home position
		state->pos.row = 0;
		state->pos.col = 0;
		if (state->mode.origin) {
		  state->pos.row += state->scrollregion_top;
		  state->pos.col += SCROLLREGION_LEFT(state);
		}

		break;

	case 0x74:
		switch(CSI_ARG(args[0])) {
		case 8: //CSI 8 ; rows ; cols t  set size
			if (argcount == 3)
				on_resize(CSI_ARG(args[1]), CSI_ARG(args[2]), state);
			break;
		default:
			handled = 0;
			break;
		}
		break;

	case INTERMED('\'', 0x7D): //DECIC
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->scrollregion_top;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = state->pos.col;
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 0, -count);

		break;

	case INTERMED('\'', 0x7E): //DECDC
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.start_row = state->scrollregion_top;
		rect.end_row   = SCROLLREGION_BOTTOM(state);
		rect.start_col = state->pos.col;
		rect.end_col   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 0, count);

		break;

	default:
		handled = 0;
		break;
	}

	if (!handled) {
		if (state->fallbacks && state->fallbacks->csi
			&& (*state->fallbacks->csi)(leader, args, argcount, intermed, command, state->fbdata
				)
		)
			return 1;

		return 0;
	}
	if (state->mode.origin) {
		LBOUND(state->pos.row, state->scrollregion_top);
		UBOUND(state->pos.row, SCROLLREGION_BOTTOM(state) - 1);
		LBOUND(state->pos.col, SCROLLREGION_LEFT(state));
		UBOUND(state->pos.col, SCROLLREGION_RIGHT(state) - 1);
	} else {
		UBOUND(state->pos.row, state->rows - 1);
		UBOUND(state->pos.col, THISROWWIDTH(state) - 1);
	}

	updatecursor(state, &oldpos, cancel_phantom);

#ifdef DEBUG
	if (state->pos.row < 0 || state->pos.row >= state->rows
			|| state->pos.col < 0 || state->pos.col >= state->cols
	) {
		fprintf(stderr, "Position out of bounds after CSI %c: (%d,%d)\n",
			command, state->pos.row, state->pos.col);
		abort();
	}

	if (SCROLLREGION_BOTTOM(state) <= state->scrollregion_top) {
		fprintf(stderr, "Scroll region height out of bounds after CSI %c: %d <= %d\n",
			 command, SCROLLREGION_BOTTOM(state), state->scrollregion_top);
		abort();
	}

	if (SCROLLREGION_RIGHT(state) <= SCROLLREGION_LEFT(state)) {
		fprintf(stderr, "Scroll region width out of bounds after CSI %c: %d <= %d\n",
			command, SCROLLREGION_RIGHT(state), SCROLLREGION_LEFT(state)
		);
		abort();
	}
#endif

	return 1;
}

//private char
//base64_one(Byte b) {
//  if (b < 26)
//     return 'A' + b;
//  ei(b < 52)
//     return 'a' + b - 26;
//  ei(b < 62)
//     return '0' + b - 52;
//  ei(b == 62)
//     return '+';
//  ei(b == 63)
//     return '/';
//  return 0;
//}

private Byte
unbase64one(char c) {
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	ei(c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	ei(c >= '0' && c <= '9')
		return c - '0' + 52;
	ei(c == '+')
		return 62;
	ei(c == '/')
		return 63;

	return 0xFF;
}

private void
osc_selection(VTermState* state, VTermStringFragment frag) {
	if (frag.initial) {
		state->tmp.selection.mask = 0;
		state->tmp.selection.state = SELECTION_INITIAL;
	}

	while(!state->tmp.selection.state && frag.len) {
		//Parse selection parameter
		switch(frag.str[0]) {
		case 'c':
			state->tmp.selection.mask |= VTERM_SELECTION_CLIPBOARD;
			break;
		case 'p':
			state->tmp.selection.mask |= VTERM_SELECTION_PRIMARY;
			break;
		case 'q':
			state->tmp.selection.mask |= VTERM_SELECTION_SECONDARY;
			break;
		case 's':
			state->tmp.selection.mask |= VTERM_SELECTION_SELECT;
			break;
		case '0':
		case '1':
		case '2':
		case '3':
		case '4':
		case '5':
		case '6':
		case '7':
			state->tmp.selection.mask |= (VTERM_SELECTION_CUT0 << (frag.str[0] - '0'));
			break;

		case ';':
			state->tmp.selection.state = SELECTION_SELECTED;
			if (!state->tmp.selection.mask)
				state->tmp.selection.mask = VTERM_SELECTION_SELECT|VTERM_SELECTION_CUT0;
			break;
		}

		frag.str++;
		frag.len--;
	}

	if (!frag.len) {
		//Clear selection if we're already finished but didn't do anything
		if (frag.final && state->selection.callbacks->set) {
		  (*state->selection.callbacks->set)(state->tmp.selection.mask, (VTermStringFragment){
					 .str     = NULL,
					 .len     = 0,
					 .initial = state->tmp.selection.state != SELECTION_SET,
					 .final   = true,
				  }, state->selection.user);
		}
		return;
	}

	if (state->tmp.selection.state == SELECTION_SELECTED) {
		if (frag.str[0] == '?') {
			state->tmp.selection.state = SELECTION_QUERY;
		} else {
			state->tmp.selection.state = SELECTION_SET_INITIAL;
			state->tmp.selection.recvpartial = 0;
		}
	}

	if (state->tmp.selection.state == SELECTION_QUERY) {
		if (state->selection.callbacks->query)
			(*state->selection.callbacks->query)(state->tmp.selection.mask, state->selection.user);
		return;
	}

	if (state->tmp.selection.state == SELECTION_INVALID)
		return;

	if (state->selection.callbacks->set) {
		Unt bufcur = 0;
		S buffer = state->selection.buffer;

		uint32_t x = 0; // Current decoding value
		int n = 0;      // Number of sextets consumed

		if (state->tmp.selection.recvpartial) {
			n = state->tmp.selection.recvpartial >> 24;
			// could be up to 18 bits of state in here
			x = state->tmp.selection.recvpartial & 0x03FFFF;

			state->tmp.selection.recvpartial = 0;
		}

		while((state->selection.buflen - bufcur) >= 3 && frag.len) {
			if (frag.str[0] == '=') {
			  if (n == 2) {
				 buffer[0] = (x >> 4) & 0xFF;
				 buffer += 1, bufcur += 1;
			  }
			  if (n == 3) {
				 buffer[0] = (x >> 10) & 0xFF;
				 buffer[1] = (x >>  2) & 0xFF;
				 buffer += 2, bufcur += 2;
			  }

			  while(frag.len && frag.str[0] == '=')
				 frag.str++, frag.len--;

			  n = 0;
			} else {
				Byte b = unbase64one(frag.str[0]);
				if (b == 0xFF) {
					DEBUG_LOG1("base64decode bad input %02X\n", (Byte)frag.str[0]);

					state->tmp.selection.state = SELECTION_INVALID;
					if (state->selection.callbacks->set) {
						(*state->selection.callbacks->set)(
						   state->tmp.selection.mask,
						   (VTermStringFragment){
						       .str     = NULL,
						       .len     = 0,
						       .initial = true,
						       .final   = true,
						   }, state->selection.user
						);
					}
					break;
				}

				x = (x << 6) | b;
				n++;
				frag.str++, frag.len--;

				if (n == 4) {
					buffer[0] = (x >> 16) & 0xFF;
					buffer[1] = (x >>  8) & 0xFF;
					buffer[2] = (x >>  0) & 0xFF;

					buffer += 3, bufcur += 3;
					x = 0;
					n = 0;
				}
			}

			if (!frag.len || (state->selection.buflen - bufcur) < 3) {
				if (bufcur) {
					VTermStringFragment setfrag = {
						   state->selection.buffer, //str
						   bufcur, //len
						   state->tmp.selection.state == SELECTION_SET_INITIAL, //initial
						   frag.final && !frag.len //final
					};
					(*state->selection.callbacks->set)(state->tmp.selection.mask, setfrag, state->selection.user);
					state->tmp.selection.state = SELECTION_SET;
				}

				buffer = state->selection.buffer;
				bufcur = 0;
			}
		}

		if (n)
			state->tmp.selection.recvpartial = (n << 24) | x;
	}
}

private int
on_osc(int command, VTermStringFragment frag, void* user) {
	VTermState* state = user;

	switch(command) {
	case 0:
		settermprop_string(state, VTERM_PROP_ICONNAME, frag);
		settermprop_string(state, VTERM_PROP_TITLE, frag);
		return 1;

	case 1:
		settermprop_string(state, VTERM_PROP_ICONNAME, frag);
		return 1;

	case 2:
		settermprop_string(state, VTERM_PROP_TITLE, frag);
		return 1;

	case 12:
		settermprop_string(state, VTERM_PROP_CURSORCOLOR, frag);
		return 1;

	case 52:
		if (state->selection.callbacks)
			osc_selection(state, frag);

		return 1;

	default:
		if (state->fallbacks && state->fallbacks->osc
		  && (*state->fallbacks->osc)(command, frag, state->fbdata)
		)
			return 1;
	}

	return 0;
}

private void
request_status_string(VTermState* state, VTermStringFragment frag) {
	VTerm* vt = state->vt;

	char* tmp = state->tmp.decrqss;

	if (frag.initial)
		tmp[0] = tmp[1] = tmp[2] = tmp[3] = 0;

	Unt i = 0;
	while(i < sizeof(state->tmp.decrqss)-1 && tmp[i])
		i++;
	while(i < sizeof(state->tmp.decrqss)-1 && frag.len--)
		tmp[i++] = (frag.str++)[0];
	tmp[i] = 0;

	if (!frag.final)
		return;

	switch(tmp[0] | tmp[1]<<8 | tmp[2]<<16) {
	case 'm': {
		//Query SGR
		long args[20];
		int const argCnt = vterm_state_getpen(state, args, sizeof(args)/sizeof(args[0]));
		Unt cur = 0;

		cur += SNPRINTF(vt->tmpbuffer + cur, vt->tmpbuffer_len - cur, ESC_S "P" "1$r"); //DCS 1$r...
		if (cur >= vt->tmpbuffer_len)
			return;

		for(int argi = 0; argi < argCnt; argi++) {
			cur += SNPRINTF(
				vt->tmpbuffer + cur,
				vt->tmpbuffer_len - cur,
				argi == argCnt - 1
					? u8"%ld"
					: (CSI_ARG_HAS_MORE(args[argi]) ? u8"%ld:" : u8"%ld;"),
				CSI_ARG(args[argi])
			);
			if (cur >= vt->tmpbuffer_len)
				return;
		}

		cur += SNPRINTF(vt->tmpbuffer + cur, vt->tmpbuffer_len - cur, "m" ESC_S "\\"); //... m ST
		if (cur >= vt->tmpbuffer_len)
			return;

		vterm_push_output_bytes(vt, vt->tmpbuffer, cur);
		return;
	}

	case 'r':
		//Query DECSTBM
		vterm_push_output_sprintf_str(vt, C1_DCS, true,
			 "1$r%d;%dr", state->scrollregion_top + 1, SCROLLREGION_BOTTOM(state));
		return;

	case 's':
		//Query DECSLRM
		vterm_push_output_sprintf_str(vt, C1_DCS, true,
			 "1$r%d;%ds", SCROLLREGION_LEFT(state)+1, SCROLLREGION_RIGHT(state)
		);
		return;

	case ' '|('q'<<8): {
		//Query DECSCUSR
		int reply;
		switch(state->mode.cursor_shape) {
		case VTERM_PROP_CURSORSHAPE_BLOCK:     reply = 2; break;
		case VTERM_PROP_CURSORSHAPE_UNDERLINE: reply = 4; break;
		default: /* VTERM_PROP_CURSORSHAPE_BAR_LEFT */ reply = 6; break;
		}
		if (state->mode.cursor_blink)
			reply--;
		vterm_push_output_sprintf_str(vt, C1_DCS, true, "1$r%d q", reply);
		return;
	}

	}

	vterm_push_output_sprintf_str(state->vt, C1_DCS, true, "0$r");
}

private int
on_dcs(S command, Unt commandlen, VTermStringFragment frag, void *user) {
	VTermState *state = user;

	if (commandlen == 2 && strneq((char*)command, "$q", 2)) {
		request_status_string(state, frag);
		return 1;
	} ei(state->fallbacks && state->fallbacks->dcs)
		if ((*state->fallbacks->dcs)(command, commandlen, frag, state->fbdata))
			return 1;

	DEBUG_LOG2("libvterm: Unhandled DCS %.*s\n", (int)commandlen, command);
	return 0;
}

private int
on_apc(VTermStringFragment frag, void* user) {
	VTermState *state = user;

	if (state->fallbacks && state->fallbacks->apc && (*state->fallbacks->apc)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all APCs are unhandled
	return 0;
}

private int
on_pm(VTermStringFragment frag, void* user) {
	VTermState* state = user;

	if (state->fallbacks && state->fallbacks->pm && (*state->fallbacks->pm)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all PMs are unhandled
	return 0;
}

private int
on_sos(VTermStringFragment frag, void* user) {
	VTermState* state = user;

	if (state->fallbacks && state->fallbacks->sos && (*state->fallbacks->sos)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all SOSs are unhandled
	return 0;
}

//Return true if success
private Boole
on_resize(Short rows, Short cols, void* user) {
	VTermState* state = user;
	VTermPos oldpos = state->pos;

	if (cols != state->cols) {
		S newtabstops = vterm_allocator_malloc(state->vt, (cols + 7) / 8);

		//TODO: This can all be done much more efficiently bytewise
		Unt col;
		for(col = 0; col < state->cols && col < cols; col++) {
			unsigned char mask = 1 << (col & 7);
			if (state->tabstops[col >> 3] & mask)
				newtabstops[col >> 3] |= mask;
			else
			  newtabstops[col >> 3] &= ~mask;
		}

		for( ; col < cols; col++) {
			unsigned char mask = 1 << (col & 7);
			if (col % 8 == 0)
				newtabstops[col >> 3] |= mask;
			else
				newtabstops[col >> 3] &= ~mask;
		}

		vterm_allocator_free(state->vt, state->tabstops);
		state->tabstops = newtabstops;
	}

	state->rows = rows;
	state->cols = cols;

	if (state->scrollregion_bottom < UNT)
		UBOUND(state->scrollregion_bottom, state->rows);
	if (state->scrollregion_right < UNT )
		UBOUND(state->scrollregion_right, state->cols);

	VTermStateFields fields;
	fields.pos = state->pos;
	fields.lineinfos[0] = state->lineinfos[0];
	fields.lineinfos[1] = state->lineinfos[1];

	if (state->callbacks && state->callbacks->resize) {
		(*state->callbacks->resize)(rows, cols, OUT &fields, state->cbdata);
		state->pos = fields.pos;

		state->lineinfos[0] = fields.lineinfos[0];
		state->lineinfos[1] = fields.lineinfos[1];
	} else {
		if (rows != state->rows) {
			for(int bufidx = BUFIDX_PRIMARY; bufidx <= BUFIDX_ALTSCREEN; bufidx++) {
				VTermLineInfo *oldlineinfo = state->lineinfos[bufidx];
				if (!oldlineinfo)
					continue;

				VTermLineInfo *newlineinfo = vterm_allocator_malloc(
						state->vt, rows * sizeof(VTermLineInfo)
				);

				Unt row;
				for(row = 0; row < state->rows && row < rows; row++) {
					newlineinfo[row] = oldlineinfo[row];
				}

				for( ; row < rows; row++) {
					newlineinfo[row] = (VTermLineInfo){ .doublewidth = 0, };
				}

				vterm_allocator_free(state->vt, state->lineinfos[bufidx]);
				state->lineinfos[bufidx] = newlineinfo;
			}
		}
	}

	state->lineinfo = state->lineinfos[state->mode.alt_screen ? BUFIDX_ALTSCREEN : BUFIDX_PRIMARY];

	if (state->at_phantom && state->pos.col < cols-1) {
		state->at_phantom = 0;
		state->pos.col++;
	}

	if (state->pos.row >= rows)
		state->pos.row = rows - 1;
	if (state->pos.col >= cols)
		state->pos.col = cols - 1;

	updatecursor(state, &oldpos, 1);

	return true;
}

private VTermParserCallbacks PARSER_TABLE = {
	on_text, //text
	on_control, //control
	on_escape, //escape
	on_csi, //csi
	on_osc, //osc
	on_dcs, //dcs
	on_apc, //apc
	on_pm, //pm
	on_sos, //sos
	on_resize //resize
};

//Return the existing state or create a new one. Return NULL when out of memory.
private VTermState *
vterm_obtain_state(VTerm *vt) {
	if (vt->state)
		return vt->state;

	VTermState *state = vterm_state_new(vt);
	if (state == NULL)
		return NULL;
	vt->state = state;

	vterm_parser_set_callbacks(vt, &PARSER_TABLE, state);

	return state;
}

private void
vterm_state_reset(VTermState *state, int hard) {
	state->scrollregion_top = 0;
	state->scrollregion_bottom = UNT;
	state->scrollregion_left = 0;
	state->scrollregion_right = UNT;

	state->mode.keypad          = 0;
	state->mode.cursor          = 0;
	state->mode.autowrap        = 1;
	state->mode.insert          = 0;
	state->mode.newline         = 0;
	state->mode.alt_screen      = 0;
	state->mode.origin          = 0;
	state->mode.leftrightmargin = 0;
	state->mode.bracketpaste    = 0;
	state->mode.report_focus    = 0;

	state->mouse_flags = 0;

  for(Unt col = 0; col < state->cols; col++)
	  if (col % 8 == 0)
		  set_col_tabstop(state, col);
	  else
		  clear_col_tabstop(state, col);

  for (Unt row = 0; row < state->rows; row++)
	  set_lineinfo(state, row, true);

  if (state->callbacks && state->callbacks->initpen)
	  (*state->callbacks->initpen)(state->cbdata);

  vterm_state_resetpen(state);

  state->gl_set = 0;
  state->gr_set = 1;
  state->gsingle_set = 0;

  //Initialise the props
  settermprop_bool(state, VTERM_PROP_CURSORVISIBLE, 1);
  settermprop_bool(state, VTERM_PROP_CURSORBLINK,   1);
  settermprop_int (state, VTERM_PROP_CURSORSHAPE,   VTERM_PROP_CURSORSHAPE_BLOCK);

  if (hard) {
	 state->pos.row = 0;
	 state->pos.col = 0;
	 state->at_phantom = 0;

	 VTermRect rect = { 0, 0, 0, 0 };
	 rect.end_row = state->rows;
	 rect.end_col =  state->cols;
	 stateErase(state, rect);
  }
}

private void
vterm_state_get_cursorpos(VTermState* state, VTermPos* cursorpos) {
	*cursorpos = state->pos;
}

private void
vterm_state_get_mousestate(VTermState* state, VTermMouseState* mousestate) {
	mousestate->pos.col = state->mouse_col;
	mousestate->pos.row = state->mouse_row;
	mousestate->buttons = state->mouse_buttons;
	mousestate->flags = state->mouse_flags;
}

private void
vterm_state_set_callbacks(VTermState* state, VTermStateCallbacks* callbacks, void* user) {
	if (callbacks) {
		state->callbacks = callbacks;
		state->cbdata = user;

		if (state->callbacks && state->callbacks->initpen)
			(*state->callbacks->initpen)(state->cbdata);
	} else {
		state->callbacks = NULL;
		state->cbdata = NULL;
	}
}


private void
vterm_state_set_unrecognized_fallbacks(
		VTermState* state, VTermStateFallbacks* fallbacks, void* user
) {
	if (fallbacks) {
		state->fallbacks = fallbacks;
		state->fbdata = user;
	} else {
		state->fallbacks = NULL;
		state->fbdata = NULL;
	}
}

private int
vterm_state_set_termprop(VTermState* state, VTermProp prop, VTermValue* val) {
	//Only store the new value of the property if usercode said it was happy.
	//This is especially important for altscreen switching
	if (state->callbacks && state->callbacks->settermprop
		  && !(*state->callbacks->settermprop)(prop, val, state->cbdata))
		return 0;

	switch(prop) {
	case VTERM_PROP_TITLE:
	case VTERM_PROP_ICONNAME:
	case VTERM_PROP_CURSORCOLOR:
		//we don't store these, just transparently pass through
		return 1;
	case VTERM_PROP_CURSORVISIBLE:
		state->mode.cursor_visible = val->boolean;
		return 1;
	case VTERM_PROP_CURSORBLINK:
		state->mode.cursor_blink = val->boolean;
		return 1;
	case VTERM_PROP_CURSORSHAPE:
		state->mode.cursor_shape = val->number;
		return 1;
	case VTERM_PROP_REVERSE:
		state->mode.screen = val->boolean;
		return 1;
	case VTERM_PROP_ALTSCREEN:
		state->mode.alt_screen = val->boolean;
		state->lineinfo = state->lineinfos[state->mode.alt_screen ? BUFIDX_ALTSCREEN : BUFIDX_PRIMARY];
		if (state->mode.alt_screen) {
			VTermRect rect = {0, 0, 0, 0};
			rect.end_row = state->rows;
			rect.end_col = state->cols;
			stateErase(state, rect);
		}
		return 1;
	case VTERM_PROP_MOUSE:
		state->mouse_flags = 0;
		if (val->number)
			state->mouse_flags |= MOUSE_WANT_CLICK;
		if (val->number == VTERM_PROP_MOUSE_DRAG)
			state->mouse_flags |= MOUSE_WANT_DRAG;
		if (val->number == VTERM_PROP_MOUSE_MOVE)
			state->mouse_flags |= MOUSE_WANT_MOVE;
		return 1;
	case VTERM_PROP_FOCUSREPORT:
		state->mode.report_focus = val->boolean;
		return 1;

	case VTERM_N_PROPS:
		return 0;
	}

	return 0;
}

private void
vterm_state_focus_in(VTermState *state) {
	if (state->mode.report_focus)
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "I");
}

private void
vterm_state_focus_out(VTermState *state) {
	if (state->mode.report_focus)
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "O");
}

//private void
//vterm_state_set_selection_callbacks(
//  VTermState *state, const VTermSelectionCallbacks *callbacks, void *user,
//  char *buffer, Unt buflen
//) {
// if (buflen && !buffer)
//   buffer = vterm_allocator_malloc(state->vt, buflen);
//
// state->selection.callbacks = callbacks;
// state->selection.user      = user;
// state->selection.buffer    = buffer;
// state->selection.buflen    = buflen;
//}

//private void
//vterm_state_send_selection(VTermState *state, VTermSelectionMask mask, VTermStringFragment frag) {
// VTerm *vt = state->vt;
//
// if (frag.initial) {
//   // TODO: support sending more than one mask bit
//   static char selection_chars[] = "cpqs";
//   int idx;
//   for(idx = 0; idx < 4; idx++)
//     if (mask & (1 << idx))
//       break;
//
//   vterm_push_output_sprintf_str(vt, C1_OSC, false, "52;%c;", selection_chars[idx]);
//
//   state->tmp.selection.sendpartial = 0;
// }
//
//  if (frag.len) {
//     Unt bufcur = 0;
//     char *buffer = state->selection.buffer;
//
//     uint32_t x = 0;
//     int n = 0;
//
//     if (state->tmp.selection.sendpartial) {
//        n = state->tmp.selection.sendpartial >> 24;
//        x = state->tmp.selection.sendpartial & 0xFFFFFF;
//
//        state->tmp.selection.sendpartial = 0;
//     }
//
//     while((state->selection.buflen - bufcur) >= 4 && frag.len) {
//        x = (x << 8) | frag.str[0];
//        n++;
//        frag.str++, frag.len--;
//
//        if (n == 3) {
//           buffer[0] = base64_one((x >> 18) & 0x3F);
//           buffer[1] = base64_one((x >> 12) & 0x3F);
//           buffer[2] = base64_one((x >>  6) & 0x3F);
//           buffer[3] = base64_one((x >>  0) & 0x3F);
//
//           buffer += 4, bufcur += 4;
//           x = 0;
//           n = 0;
//        }
//
//        if (!frag.len || (state->selection.buflen - bufcur) < 4) {
//           if (bufcur)
//              vterm_push_output_bytes(vt, state->selection.buffer, bufcur);
//
//           buffer = state->selection.buffer;
//           bufcur = 0;
//        }
//     }
//
//     if (n)
//        state->tmp.selection.sendpartial = (n << 24) | x;
//  }
//
//  if (frag.final) {
//     if (state->tmp.selection.sendpartial) {
//        int n      = state->tmp.selection.sendpartial >> 24;
//        uint32_t x = state->tmp.selection.sendpartial & 0xFFFFFF;
//        char *buffer = state->selection.buffer;
//
//        // n is either 1 or 2 now
//        x <<= (n == 1) ? 16 : 8;
//
//        buffer[0] = base64_one((x >> 18) & 0x3F);
//        buffer[1] = base64_one((x >> 12) & 0x3F);
//        buffer[2] = (n == 1) ? '=' : base64_one((x >>  6) & 0x3F);
//        buffer[3] = '=';
//
//        vterm_push_output_sprintf_str(vt, 0, true, "%.*s", 4, buffer);
//    } else
//        vterm_push_output_sprintf_str(vt, 0, true, "");
//  }
//}

//}}}
//}}}
//{{{auxiliary functions


typedef struct sb_line_S {
	Unt cols;   //can differ per line
	Arr(CellDeco) sb_cells;   //allocated
	CellDeco sb_fillDeco;   //for short line
	S sb_text;   //for scrollbackPostponed
} ScrollbackLine;

//typedef Terminal in eegl.h@@structs
struct Terminal {
	Terminal* next;

	VTerm* vterm;
	Job* job;
	Book* book;

	//Set when setting the size of a vterm, reset after redrawing.
	int vterm_size_changed;

	int isNormalMode; //true: Terminal-Normal mode
	int isChannelClosing;
	int isChannelClosed;
	int isChannelRecentlyClosed; //still need to handle tl_finish

	int tl_finish;
#define TL_FINISH_UNSET   ZERO
#define TL_FINISH_CLOSE     'c'   //++close or :terminal without argument
#define TL_FINISH_NOCLOSE   'n'   //++noclose
#define TL_FINISH_OPEN      'o'   //++open
	S openComm;
	S tl_eof_chars;
	S tl_api;   //prefix for terminal API function

	S tl_arg0_cmd;   //To format the status bar

	S command;
	S tl_kill;

	//last known vterm size
	Unt rows;
	Unt cols;

	S title; //NULL or allocated
	S tl_status_text; //NULL or allocated

	//Range of screen rows to update.  Zero based.
	int dirtyRowStart; //MAX_ROW if nothing dirty
	int dirtyRowEnd;   //row below last one to update
	Boole dirtySnapshot;  //text updated after making snapshot
	Boole timerSet;
	ProfTime timerDue;
	Unt postponedScroll;   //to be scrolled up

	ArrayList scrollback;
	int scrollbackScrolled;
	ArrayList scrollbackPostponed;

	S hiliteName; //replaces "Terminal"; allocated

	CellDeco cellDeco;

	LineNr topDiffRows;   //rows of top diff file or zero
	LineNr bottDiffRows;   //rows of bottom diff file

	VTermPos   cursorPos;
	int tl_cursor_visible;
	int tl_cursor_blink;
	int tl_cursor_shape;  //1: block, 2: underline, 3: bar
	Byte* tl_cursor_color; //NULL or allocated

	int tl_using_altscreen;
	ArrayList oscBuilder;       //incomplete OSC string
};

#define TMODE_ONCE 1       //CTRL-\ CTRL-N used
#define TMODE_LOOP 2       //CTRL-W N used

//List of all active terminals.
private Terminal *fstTermP = NULL;

//Terminal active in terminal_loop().
private Terminal *in_terminal_loop = NULL;

#define MAX_ROW 999999       //used for dirtyRowEnd to update all rows
#define KEY_BUF_LEN 200

#define FOR_ALL_TERMS(term)   \
	 for ((term) = fstTermP; (term) != NULL; (term) = (term)->next)


private void handle_postponed_scrollback(Terminal *term);

//The character that we know (or assume) that the terminal expects for the
//backspace key.
private int term_backspace_char = BS;

//Store the last set and the desired cursor properties, so that we only update
//them when needed.  Doing it unnecessary may result in flicker.
private S last_set_cursor_color = NULL;
private S desired_cursor_color = NULL;
private int   last_set_cursor_shape = -1;
private int   desired_cursor_shape = -1;
private int   last_set_cursor_blink = -1;
private int   desired_cursor_blink = -1;

private int
cursor_color_equal(S lhs_color, S rhs_color) {
	if (lhs_color && rhs_color)
		return STRCMP(lhs_color, rhs_color) == 0;
	return !lhs_color && !rhs_color;
}

private void
cursor_color_copy(OUT S* to_color, S from_color) {
	//Avoid a free & alloc if the value is already right.
	if (cursor_color_equal(*to_color, from_color))
		return;
	eeglFree(*to_color);
	*to_color = (from_color == NULL) ? NULL : copyStr(from_color);
}

private S
cursor_color_get(S color) {
	return color ? color : u8"";
}


//Parse 'termwinsize' and set "rows" and "cols" for the terminal size in the current portal.
//Set "rows" and/or "cols" to 0 when it should follow the portal size.
//Return true if the size is the minimum size: "24*80".
private Boole
parse_termwinsize(Portal *po, OUT Unt* rows, OUT Unt* cols) {

	*rows = 0;
	*cols = 0;
	if (*po->o.termWinSize == ZERO)
		return false;

	S p = firstOccurrence(po->o.termWinSize, 'x');

	//Syntax of value was already checked when it's set.
	Boole minsize = false;
	if (!p) {
		minsize = true;
		p = firstOccurrence(po->o.termWinSize, '*');
	}
	*rows = atoi((char *)po->o.termWinSize);
	*cols = atoi((char *)p + 1);
	if (*rows > VTERM_MAX_ROWS)
		*rows = VTERM_MAX_ROWS;
	if (*cols > VTERM_MAX_COLS)
		*cols = VTERM_MAX_COLS;
	return minsize;
}

//Determine the terminal size from 'termwinsize' and the current portal.
private void
set_term_and_win_size(Terminal *term, JobOptions *opt) {

	term->rows = curPor->height;
	term->cols = curPor->width;

	Unt rows, cols;
	Boole minsize = parse_termwinsize(curPor, &rows, &cols);
	if (minsize) {
		if (term->rows < rows)
			term->rows = rows;
		if (term->cols < cols)
			term->cols = cols;
	}
	if ((opt->set1 & JO2_TERM_ROWS))
		term->rows = opt->jo_term_rows;
	ei (rows != 0)
		term->rows = rows;
	if ((opt->set1 & JO2_TERM_COLS))
	term->cols = opt->jo_term_cols;
	 ei (cols != 0)
	term->cols = cols;

	if (!opt->jo_hidden) {
		if (term->rows != (Unt)curPor->height)
			portSetHeight(term->rows, curPor);
		if (term->cols != (Unt)curPor->width)
			portSetWidth(term->cols, curPor);

		//Set 'winsize' now to avoid a resize at the next redraw.
		if (!minsize && curPor->o.termWinSize) {
			Byte buf[100];

			eeSnprintf(buf, 100, "%dx%d", term->rows, term->cols);
			optChangeAndReportError(u8"termwinsize", optStr(buf), SET_LOCAL);
		}
	}
}

//Initialize job options for a terminal job. Caller may overrule some of them.
pub void
init_job_options(JobOptions *opt) {
	CLEAR_POINTER(opt);

	opt->mode = CH_MODE_RAW;
	opt->jo_out_mode = CH_MODE_RAW;
	opt->jo_err_mode = CH_MODE_RAW;
	opt->set = JO_MODE | JO_OUT_MODE | JO_ERR_MODE;
}

//Set job options mandatory for a terminal job.
private void
setup_job_options(JobOptions *opt, int rows, int cols) {
	if (!(opt->set & JO_OUT_IO)) {
		//Connect stdout to the terminal.
		opt->ioMode[PART_OUT] = JIO_BUFFER;
		opt->ioText[PART_OUT] = curBook->fiNum;
		opt->jo_modifiable[PART_OUT] = 0;
		opt->set |= JO_OUT_IO + JO_OUT_BUF + JO_OUT_MODIFIABLE;
	}

	if (!(opt->set & JO_ERR_IO)) {
		//Connect stderr to the terminal.
		opt->ioMode[PART_ERR] = JIO_BUFFER;
		opt->ioText[PART_ERR] = curBook->fiNum;
		opt->jo_modifiable[PART_ERR] = 0;
		opt->set |= JO_ERR_IO + JO_ERR_BUF + JO_ERR_MODIFIABLE;
	}

	opt->jo_pty = true;
	if ((opt->set1 & JO2_TERM_ROWS) == 0)
		opt->jo_term_rows = rows;
	if ((opt->set1 & JO2_TERM_COLS) == 0)
		opt->jo_term_cols = cols;
}

//Check for any pending input or messages.
private Boole
mch_check_messages(void) {
	return waitForChar(0L, NULL, true);
}


//Flush messages on channels.
private void
term_flush_messages(void) {
	mch_check_messages();
	parse_queued_messages();
}

//Close a terminal book (and its portal). Used when creating the terminal fails.
private void
closeFailedTerminalBook(Book* book, Book* old_curBook) {
	if (old_curBook) {
		--curBook->countPortals;
		curBook = old_curBook;
		curPor->book = curBook;
		++curBook->countPortals;
	}
	CHECK_CURBOOK;

	//Wiping out the book will also close the portal
	bookDo(DOBOOK_WIPE, DOBOOK_FIRST, FORWARD, book->fiNum, DOBOOK_FORCEIT);
}

private S
get_terminaloname(Expand*, int idx) {
	//Note: Keep this in sync with c_terminal.
	static S p_termopt_values[] = { SMAP((S),
		"close",
		"noclose",
		"open",
		"curPor",
		"hidden",
		"norestore",
		"shell",
		"kill=",
		"rows=",
		"cols=",
		"eof=",
		"type=",
		"api="
	)};

	if (idx < (int)ARRAY_LENGTH(p_termopt_values))
		return p_termopt_values[idx];
	return NULL;
}

private S
get_termkill_name(Expand*, int idx) {
	//These are platform-specific values used for job_stop(). They are defined
	//in each platform's chSendSignalToJob(). Just use a unified auto-complete list for simplicity.
	static S p_termkill_values[] = { SMAP((S),
		"term",
		"hup",
		"quit",
		"int",
		"kill",
		"winch"
	)};

	if (idx < (int)ARRAY_LENGTH(p_termkill_values))
		return (Byte*)p_termkill_values[idx];
	return NULL;
}

//Command-line expansion for :terminal [options]
pub int
expand_terminal_opt(S pat, Expand* xp, RegMatch* rmp, OUT ExpandMatch* matches) {
	if (xp->input.c > xp->fullInput && *(xp->input.c - 1) == '=') {
		Byte *(*cb)(Expand *, int) = NULL;

		S name_end = xp->input.c - 1;
		if (name_end - xp->fullInput >= 4 && STRNCMP(name_end - 4, "kill", 4) == 0)
			 cb = get_termkill_name;

		if (cb) {
			return expandGeneric(
				 pat,
				 xp,
				 rmp,
				 cb,
				 false,
				 OUT matches
			);
		}
		return FAIL;
	}
	return expandGeneric(
		 pat,
		 xp,
		 rmp,
		 get_terminaloname,
		 false,
		 OUT matches
	);
}

//Free the scrollback buffer for "term".
private void
free_scrollback(Terminal* term) {
	int i;

	for (i = 0; i < term->scrollback.len; ++i)
		eeglFree(((ScrollbackLine *)term->scrollback.c + i)->sb_cells);
	ga_clear(&term->scrollback);
	for (i = 0; i < term->scrollbackPostponed.len; ++i)
		eeglFree(((ScrollbackLine *)term->scrollbackPostponed.c + i)->sb_cells);
	ga_clear(&term->scrollbackPostponed);
}

//Get the part that is connected to the tty. Normally this is PART_IN, but
//when writing buffer lines to the job it can be another. This makes it possible to do
//"1,5term vim -".
private ChannelFdKind
get_tty_part(Terminal* term) {
	ChannelFdKind parts[3] = {PART_IN, PART_OUT, PART_ERR};

	for (Unt i = 0; i < 3; ++i) {
		int fd = motJobGetFd(term->job, parts[i]);

		if (mch_isatty(fd))
			return parts[i];
	}
	return PART_IN;
}

//Read any vterm output and send it on the channel.
private void
term_forward_output(Terminal *term) {
	VTerm* vterm = term->vterm;
	Byte buf[KEY_BUF_LEN];
	Unt curlen = vterm_output_read(vterm, buf, KEY_BUF_LEN);

	if (curlen > 0)
		channel_send(motJobGetChannel(term->job), get_tty_part(term), buf, (int)curlen, NULL);
}

//Write job output "msg[len]" to the vterm.
private void
term_write_job_output(Terminal* term, S msg_arg, Unt len_arg) {
	S msg = msg_arg;
	Unt len = len_arg;
	VTerm* vterm = term->vterm;
	Unt prevlen = vterm_output_get_buffer_current(vterm);
	Unt limit = p_twsl * term->cols * 3;

	//Limit the length to @termwinscroll * cols * 3 bytes.  Keep the text at the end.
	if (len > limit) {
		S p = msg + len - limit;

		p -= mb_head_off(msg, p);
		len -= p - msg;
		msg = p;
	}

	vterm_input_write(vterm, msg, len);

	//flush vterm buffer when vterm responded to control sequence
	if (prevlen != vterm_output_get_buffer_current(vterm))
		term_forward_output(term);

	//this invokes the damage callbacks
	vterm_screen_flush_damage(vterm_obtain_screen(vterm));
}

private void
position_cursor(Portal *po, VTermPos* pos) {
	po->cursorRow = MIN((int)pos->row, MAX(0, (int)po->height - 1));
	po->cursorCol = MIN((int)pos->col, MAX(0, (int)po->width - 1));
	if (portalIsPopup(po)) {
		po->cursorRow += popup_top_extra(po);
		po->cursorCol += popup_left_extra(po);
		po->flags |= WFLAG_WCOL_OFF_ADDED | WFLAG_WROW_OFF_ADDED;
	} else
		po->flags &= ~(WFLAG_WCOL_OFF_ADDED | WFLAG_WROW_OFF_ADDED);
	po->cacheState |= (VALID_WCOL|VALID_WROW);
}

private void
update_cursor(Terminal *term, int redraw) {
	if (term->isNormalMode)
		return;
	//avoid the cursor positioned below the last used line
	setcursor();
	if (redraw) {
		if (term->book == curBook && term->tl_cursor_visible)
			cursor_on();
		uiOutFlush();
	}
}

//Send a mouse position and click to the vterm
private int
sendMouse(VTerm *vterm, int button, int pressed) {
	VTermModifier   mod = VTERM_MOD_NONE;
	int row = mouseRowG - curPor->windowRow;
	int col = mouseColG - curPor->windowCol;

	if (portalIsPopup(curPor)) {
		row -= popup_top_extra(curPor);
		col -= popup_left_extra(curPor);
	}
	vterm_mouse_move(vterm, row, col, mod);
	if (button != 0)
		vterm_mouse_button(vterm, button, pressed, mod);
	return true;
}

private int enter_mouse_col = -1;

//Handle a mouse click, drag or release. Return true when a mouse event is sent to the terminal.
private int
handleMouseEvent(VTerm *vterm, Unt key) {
	//For modeless selection mouse drag and release events are ignored, unless they are preceded
	//with a mouse down event
	static Boole ignoreDragRelease = true;
	VTermMouseState mouse_state;

	vterm_state_get_mousestate(vterm_obtain_state(vterm), &mouse_state);
	if (mouse_state.flags == 0) {
		//Terminal is not using the mouse, use modeless selection.
		switch (key) {
		case K_LEFTDRAG:
		case K_LEFTRELEASE:
		case K_RIGHTDRAG:
		case K_RIGHTRELEASE:
			//Ignore drag and release events when the button-down wasn't seen before.
			if (ignoreDragRelease && enter_mouse_col < 0)
				break;
			//FALLTHROUGH
		case K_LEFTMOUSE:
		case K_RIGHTMOUSE:
			break;

		case K_MIDDLEMOUSE:
			insert_reg('*', true);
			break;
		}
		enter_mouse_col = -1;
		return false;
	}
	enter_mouse_col = -1;

	switch (key) {
	case K_LEFTMOUSE:
	case K_LEFTMOUSE_NM:   sendMouse(vterm, 1, 1); break;
	case K_LEFTDRAG:   sendMouse(vterm, 1, 1); break;
	case K_LEFTRELEASE:
	case K_LEFTRELEASE_NM:   sendMouse(vterm, 1, 0); break;
	case K_MOUSEMOVE:   sendMouse(vterm, 0, 0); break;
	case K_MIDDLEMOUSE:   sendMouse(vterm, 2, 1); break;
	case K_MIDDLEDRAG:   sendMouse(vterm, 2, 1); break;
	case K_MIDDLERELEASE:   sendMouse(vterm, 2, 0); break;
	case K_RIGHTMOUSE:   sendMouse(vterm, 3, 1); break;
	case K_RIGHTDRAG:   sendMouse(vterm, 3, 1); break;
	case K_RIGHTRELEASE:   sendMouse(vterm, 3, 0); break;
	}
	return true;
}

//Convert typed key "c" with modifiers "modmask" into bytes to send to the job.
//Return the number of bytes in "buf".
private int
term_convert_key(Terminal *term, Unt c, int modmask, S buf) {
	VTerm       *vterm = term->vterm;
	VTermKey       key = VTERM_KEY_NONE;
	VTermModifier   mod = VTERM_MOD_NONE;
	int          other = false;

	switch (c) {
	//don't use VTERM_KEY_ENTER, it may do an unwanted conversion

	//don't use VTERM_KEY_BACKSPACE, it always becomes 0x7f DEL
	case K_BS:      c = term_backspace_char; break;

	case ESC:      key = VTERM_KEY_ESCAPE; break;
	case K_DEL:      key = VTERM_KEY_DEL; break;
	case K_DOWN:      key = VTERM_KEY_DOWN; break;
	case K_S_DOWN:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_DOWN; break;
	case K_END:      key = VTERM_KEY_END; break;
	case K_S_END:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_END; break;
	case K_C_END:      mod = VTERM_MOD_CTRL;
				key = VTERM_KEY_END; break;
	case K_F10:      key = VTERM_KEY_FUNCTION(10); break;
	case K_F11:      key = VTERM_KEY_FUNCTION(11); break;
	case K_F12:      key = VTERM_KEY_FUNCTION(12); break;
	case K_F1:      key = VTERM_KEY_FUNCTION(1); break;
	case K_F2:      key = VTERM_KEY_FUNCTION(2); break;
	case K_F3:      key = VTERM_KEY_FUNCTION(3); break;
	case K_F4:      key = VTERM_KEY_FUNCTION(4); break;
	case K_F5:      key = VTERM_KEY_FUNCTION(5); break;
	case K_F6:      key = VTERM_KEY_FUNCTION(6); break;
	case K_F7:      key = VTERM_KEY_FUNCTION(7); break;
	case K_F8:      key = VTERM_KEY_FUNCTION(8); break;
	case K_F9:      key = VTERM_KEY_FUNCTION(9); break;
	case K_HOME:      key = VTERM_KEY_HOME; break;
	case K_S_HOME:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_HOME; break;
	case K_C_HOME:      mod = VTERM_MOD_CTRL;
				key = VTERM_KEY_HOME; break;
	case K_INS:      key = VTERM_KEY_INS; break;
	case K_K0:      key = VTERM_KEY_KP_0; break;
	case K_K1:      key = VTERM_KEY_KP_1; break;
	case K_K2:      key = VTERM_KEY_KP_2; break;
	case K_K3:      key = VTERM_KEY_KP_3; break;
	case K_K4:      key = VTERM_KEY_KP_4; break;
	case K_K5:      key = VTERM_KEY_KP_5; break;
	case K_K6:      key = VTERM_KEY_KP_6; break;
	case K_K7:      key = VTERM_KEY_KP_7; break;
	case K_K8:      key = VTERM_KEY_KP_8; break;
	case K_K9:      key = VTERM_KEY_KP_9; break;
	case K_KDEL:      key = VTERM_KEY_DEL; break; //TODO
	case K_KDIVIDE:      key = VTERM_KEY_KP_DIVIDE; break;
	case K_KEND:      key = VTERM_KEY_KP_1; break; //TODO
	case K_KENTER:      key = VTERM_KEY_KP_ENTER; break;
	case K_KHOME:      key = VTERM_KEY_KP_7; break; //TODO
	case K_KINS:      key = VTERM_KEY_KP_0; break; //TODO
	case K_KMINUS:      key = VTERM_KEY_KP_MINUS; break;
	case K_KMULTIPLY:   key = VTERM_KEY_KP_MULT; break;
	case K_KPAGEDOWN:   key = VTERM_KEY_KP_3; break; //TODO
	case K_KPAGEUP:      key = VTERM_KEY_KP_9; break; //TODO
	case K_KPLUS:      key = VTERM_KEY_KP_PLUS; break;
	case K_KPOINT:      key = VTERM_KEY_KP_PERIOD; break;
	case K_LEFT:      key = VTERM_KEY_LEFT; break;
	case K_S_LEFT:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_LEFT; break;
	case K_C_LEFT:      mod = VTERM_MOD_CTRL;
				key = VTERM_KEY_LEFT; break;
	case K_PAGEDOWN:   key = VTERM_KEY_PAGEDOWN; break;
	case K_PAGEUP:      key = VTERM_KEY_PAGEUP; break;
	case K_RIGHT:      key = VTERM_KEY_RIGHT; break;
	case K_S_RIGHT:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_RIGHT; break;
	case K_C_RIGHT:      mod = VTERM_MOD_CTRL;
				key = VTERM_KEY_RIGHT; break;
	case K_UP:      key = VTERM_KEY_UP; break;
	case K_S_UP:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_UP; break;
	case TAB:      key = VTERM_KEY_TAB; break;
	case K_S_TAB:      mod = VTERM_MOD_SHIFT;
				key = VTERM_KEY_TAB; break;

	case K_MOUSEUP:      other = sendMouse(vterm, 5, 1); break;
	case K_MOUSEDOWN:   other = sendMouse(vterm, 4, 1); break;
	case K_MOUSELEFT:   other = sendMouse(vterm, 7, 1); break;
	case K_MOUSERIGHT:   other = sendMouse(vterm, 6, 1); break;

	case K_LEFTMOUSE:
	case K_LEFTMOUSE_NM:
	case K_LEFTDRAG:
	case K_LEFTRELEASE:
	case K_LEFTRELEASE_NM:
	case K_MOUSEMOVE:
	case K_MIDDLEMOUSE:
	case K_MIDDLEDRAG:
	case K_MIDDLERELEASE:
	case K_RIGHTMOUSE:
	case K_RIGHTDRAG:
	case K_RIGHTRELEASE:
		if (!handleMouseEvent(vterm, c))
			return 0;
		other = true;
		break;

	case K_X1MOUSE:      /* TODO */ return 0;
	case K_X1DRAG:      /* TODO */ return 0;
	case K_X1RELEASE:   /* TODO */ return 0;
	case K_X2MOUSE:      /* TODO */ return 0;
	case K_X2DRAG:      /* TODO */ return 0;
	case K_X2RELEASE:   /* TODO */ return 0;

	case K_IGNORE:      return 0;
	case K_NOP:      return 0;
	case K_UNDO:      return 0;
	case K_HELP:      return 0;
	case K_XF1:      key = VTERM_KEY_FUNCTION(1); break;
	case K_XF2:      key = VTERM_KEY_FUNCTION(2); break;
	case K_XF3:      key = VTERM_KEY_FUNCTION(3); break;
	case K_XF4:      key = VTERM_KEY_FUNCTION(4); break;
	case K_DROP:      return 0;
	case K_CURSORHOLD:   return 0;
	case K_PS:
		vterm_keyboard_start_paste(vterm);
		other = true;
		break;
	case K_PE:
			vterm_keyboard_end_paste(vterm);
			other = true;
			break;
	}

	//add modifiers for the typed key
	if (modmask & MOD_MASK_SHIFT)
		mod |= VTERM_MOD_SHIFT;
	if (modmask & MOD_MASK_CTRL)
		mod |= VTERM_MOD_CTRL;
	if (modmask & (MOD_MASK_ALT | MOD_MASK_META))
		mod |= VTERM_MOD_ALT;

	//Ctrl-Shift-i may have the key "I" instead of "i", but for the kitty
	//keyboard protocol should use "i".  Applies to all ascii letters.
	if (ASCII_ISUPPER(c)
			 && vterm_is_kitty_keyboard(vterm)
			 && mod == (VTERM_MOD_CTRL | VTERM_MOD_SHIFT))
		c = TOLOWER_ASC(c);

	//Convert special keys to vterm keys:
	//- Write keys to vterm: vterm_keyboard_key()
	//- Write output to channel.
	if (key != VTERM_KEY_NONE)
		//Special key, let vterm convert it.
		vterm_keyboard_key(vterm, key, mod);
	ei (!other)
		//Normal character, let vterm convert it.
		vterm_keyboard_unichar(vterm, c, mod);

	//Read back the converted escape sequence.
	return (int)vterm_output_read(vterm, buf, KEY_BUF_LEN);
}

//Return true if the job for "term" is still running. If "check_job_status" is true, update the
//job status. NOTE: "term" may be freed by callbacks.
private Boole
term_job_running_check(Terminal* term, Boole check_job_status) {
	//Also consider the job finished when the channel is closed, to avoid a
	//race condition when updating the title.
	if (!term || !term->job || !channel_is_open(motJobGetChannel(term->job)))
		return false;

	Job* job = term->job;

	//Careful: Checking the job status may invoke callbacks, which close
	//the book and terminate "term".  However, "job" will not be freed yet.
	if (check_job_status)
		job_status(job);
	return motJobGetStatus(job) == JOB_STARTED
			 || (motJobGetChannel(job) && motJobIsKeepOpen(job));
}

//Return true if the job for "term" is still running.
pub Boole
term_job_running(Terminal* term) {
	return term_job_running_check(term, false);
}

//Return true if the job for "term" is still running, ignoring the job was "NONE".
pub int
term_job_running_not_none(Terminal *term) {
	return term_job_running(term) && !term_none_open(term);
}

//Return true if "term" has an active channel and used ":term NONE".
pub int
term_none_open(Terminal *term) {
	//Also consider the job finished when the channel is closed, to avoid a
	//race condition when updating the title.
	return term
		&& term->job
		&& channel_is_open(motJobGetChannel(term->job))
		&& motJobIsKeepOpen(term->job);
}

//Used to confirm whether we would like to kill a terminal. Return OK when the user confirms to
//kill it. Return FAIL if the user selects otherwise.
pub int
term_confirm_stop(Book* book) {
	Byte buff[DIALOG_MSG_SIZE];

	dialog_msg(buff, _("Kill job in \"%s\"?"), bookGetFname(book));
	int ret = eeDialog_yesno(EE_QUESTION, NULL, buff, 1);
	if (ret == EE_YES)
		return OK;
	else
		return FAIL;
}

//Add the last line of the scrollback buffer to the buffer in the portal.
private void
add_scrollback_line_to_buffer(Terminal *term, S text, Unt len) {
	Book* book = term->book;
	int empty = (book->mem.flags & ML_EMPTY);
	LineNr lnum = book->mem.lineCount;

	memAppendBook(term->book, lnum, text, len + 1, false);
	if (empty) {
		//Delete the empty line that was in the empty buffer.
		ml_deleteBufLine(book, 1);
	}
}

private int
equal_celattr(CellDeco *a, CellDeco *b) {
	return a->fg == b->fg && a->bg == b->bg;
}

//Add an empty scrollback line to "term".  When "lnum" is not zero, add the
//line at this position.  Otherwise at the end.
private int
add_empty_scrollback(Terminal *term, CellDeco *fillDeco, int lnum){
	if (ga_grow(&term->scrollback, 1) == FAIL)
		return false;

	ScrollbackLine *line = (ScrollbackLine *)term->scrollback.c + term->scrollback.len;

	if (lnum > 0) {
		int i;

		for (i = 0; i < term->scrollback.len - lnum; ++i) {
			*line = *(line - 1);
			--line;
		}
	}
	line->cols = 0;
	line->sb_cells = NULL;
	line->sb_fillDeco = *fillDeco;
	++term->scrollback.len;
	return OK;
}

//Remove the terminal contents from the scrollback and the buffer. Used before adding a new
//scrollback line or updating the buffer for lines displayed in the terminal.
private void
cleanup_scrollback(Terminal *term) {
	ScrollbackLine   *line;
	ArrayList   *gap;

	curBook = term->book;
	gap = &term->scrollback;
	while (curBook->mem.lineCount > term->scrollbackScrolled && gap->len > 0) {
		ml_delete(curBook->mem.lineCount);
		line = (ScrollbackLine *)gap->c + gap->len - 1;
		eeglFree(line->sb_cells);
		--gap->len;
	}
	curBook = curPor->book;
	if (curBook == term->book)
		check_cursor();
}

//Add the current lines of the terminal to scrollback and to the buffer.
private void
update_snapshot(Terminal* term) {
	VTermScreen* screen;
	int lines_skipped = 0;
	VTermPos pos;
	ScreenCell cell;
	CellDeco fillDeco, newFillDeco;
	CellDeco* p;

	ch_log(
		term->job ? motJobGetChannel(term->job) : null, "Adding terminal portal snapshot to buffer"
	);

	//First remove the lines that were appended before, they might be outdated.
	cleanup_scrollback(term);

	screen = vterm_obtain_screen(term->vterm);
	fillDeco = newFillDeco = term->cellDeco;
	for (pos.row = 0; pos.row < term->rows; ++pos.row) {
		Unt len = 0;
		for (pos.col = 0; pos.col < term->cols; ++pos.col)
			if (vterm_screen_get_cell(screen, pos, OUT &cell) != 0 && cell.chars[0] != ZERO) {
				len = pos.col + 1;
				newFillDeco = term->cellDeco;
			} else
				//Assume the last deco is the filler deco
				newFillDeco = cell.deco;

		if (len == 0 && equal_celattr(&newFillDeco, &fillDeco))
			++lines_skipped;
		else {
			while (lines_skipped > 0) {
				//Line was skipped, add an empty line.
				--lines_skipped;
				if (add_empty_scrollback(term, &fillDeco, 0) == OK)
					 add_scrollback_line_to_buffer(term, u8"", 0);
			}

			if (len == 0)
				p = null;
			else
				p = ALLOC_MULT(CellDeco, len);

			if ((p || len == 0) && ga_grow(&term->scrollback, 1) == OK) {
				ArrayList    ga;
				int width;
				ScrollbackLine *line = (ScrollbackLine *)term->scrollback.c + term->scrollback.len;

				ga_init2(&ga, 1, 100);
				for (pos.col = 0; pos.col < len; pos.col += width) {
					width = 1;
					if (vterm_screen_get_cell(screen, pos, OUT &cell) == 0) {
						CLEAR_POINTER(p + pos.col);
						if (ga_grow(&ga, 1) == OK)
						    ga.len += mb_char2bytes(' ', (S)ga.c + ga.len);
					} else {
						p[pos.col] = cell.deco;
						if (width == 2)
						    //second cell of double-width character has the same decorations.
						    p[pos.col + 1] = p[pos.col];

						//Each character can be up to 6 bytes.
						if (ga_grow(&ga, MAX_COMBINED_SYMBOLS * 6) == OK) {
						   int c;

						   for (Unt i = 0; (c = cell.chars[i]) > 0 || i == 0; ++i)
						      ga.len += mb_char2bytes(c == ZERO ? ' ' : c, (S)ga.c + ga.len);
						}
					}
				}
				line->cols = len;
				line->sb_cells = p;
				line->sb_fillDeco = newFillDeco;
				fillDeco = newFillDeco;
				++term->scrollback.len;

				if (ga_grow(&ga, 1) == FAIL)
					add_scrollback_line_to_buffer(term, u8"", 0);
				else {
					*((S)ga.c + ga.len) = ZERO;
					add_scrollback_line_to_buffer(term, ga.c, ga.len);
				}
				ga_clear(&ga);
			 } else
				eeglFree(p);
		}
	}

	//Add trailing empty lines.
	for (pos.row = term->scrollback.len;
		  pos.row < term->scrollbackScrolled + term->cursorPos.row;
		  ++pos.row
	) {
		if (add_empty_scrollback(term, &fillDeco, 0) == OK)
			add_scrollback_line_to_buffer(term, u8"", 0);
	}

	term->dirtySnapshot = false;
	term->timerSet = false;
}

//Loop over all portals in the current tab, and also curPor, which is not
//encountered when using a terminal in a popup portal.
//Return true if "*po" was set to the next portal.
private int
forAllPortalsAndCurPort(OUT Portal **po, OUT int *did_curPor) {
	if (!*po)
		*po = firstPor;
	ei ((*po)->next)
		*po = (*po)->next;
	ei (!*did_curPor)
		*po = curPor;
	else
		return false;
	if (*po == curPor)
		*did_curPor = true;
	return true;
}

//If needed, add the current lines of the terminal to scrollback and to the
//buffer. Called after the job has ended and when switching to Terminal-Normal mode.
//When "redraw" is true redraw the portals that show the terminal.
private void
may_move_terminal_to_buffer(Terminal* term, int redraw) {
	if (!term->vterm)
		return;

	//Update the snapshot only if something changes or the buffer does not have all the lines.
	if (term->dirtySnapshot || term->book->mem.lineCount <= term->scrollbackScrolled) {
		update_snapshot(term);
	}

	//Obtain the current background color.
	vterm_state_get_default_colors(
		vterm_obtain_state(term->vterm), OUT &term->cellDeco.fg, OUT &term->cellDeco.bg
	);

	if (redraw) {
		Portal* po = NULL;
		int did_curPor = false;

		while (forAllPortalsAndCurPort(OUT &po, OUT &did_curPor)) {
			if (po->book == term->book) {
				po->cursor.lnum = term->book->mem.lineCount;
				po->cursor.col = 0;
				po->cacheState = 0;
				if (po->cursor.lnum >= (int)po->height) {
					LineNr min_topline = po->cursor.lnum - po->height + 1;

					if (po->topLine < min_topline)
						po->topLine = min_topline;
				}
				redrawPortLater(po, UPD_NOT_VALID);
			}
		}
	}
}

//Check if any terminal timer expired.  If so, copy text from the terminal to the buffer.
//Return the time until the next timer will expire.
pub int
term_check_timers(int next_due_arg, ProfTime* now) {
	Terminal* term;
	int next_due = next_due_arg;

	FOR_ALL_TERMS(term) {
		if (term->timerSet && !term->isNormalMode) {
			Long this_due = proftime_time_left(&term->timerDue, now);

			if (this_due <= 1) {
				term->timerSet = false;
				may_move_terminal_to_buffer(term, false);
			} ei (next_due == -1 || next_due > this_due)
				next_due = this_due;
		}
	}

	return next_due;
}

//When "normal_mode" is true set the terminal to Terminal-Normal mode, otherwise end it.
private void
set_terminal_mode(Terminal *term, int normal_mode) {
	term->isNormalMode = normal_mode;
	may_trigger_modechanged();
	if (!normal_mode)
		handle_postponed_scrollback(term);
	EE_CLEAR(term->tl_status_text);
}

//Called after the job is finished and Terminal mode is not active:
//Move the vterm contents into the scrollback buffer and free the vterm.
private void
cleanup_vterm(Terminal *term) {
	set_terminal_mode(term, false);
	if (term->tl_finish != TL_FINISH_CLOSE)
		may_move_terminal_to_buffer(term, true);
	term_free_vterm(term);
}

//When "modify_other_keys" is set, then vgetc() should not reduce a key with modifiers into a basic
//key.  However, we may only find out after calling vgetc().
typedef enum {
	NRKS_NONE,   //initial value
	NRKS_CHECK,  //modify_other_keys was off before calling vgetc()
	NRKS_SET,    //no_reduce_keys was incremented in term_vgetc() or
				 //check_no_reduce_keys(), must be decremented.
} reduce_key_state_T;

private reduce_key_state_T  no_reduce_key_state = NRKS_NONE;

//Get a key from the user with terminal mode mappings.
//Note: while waiting a terminal may be closed and freed if the channel is
//closed and ++close was used.  This may even happen before we get here.
private int
term_vgetc(void) {
	int save_State = stateG;

	stateG = MODE_TERMINAL;
	gotInterruptG = false;

	no_reduce_key_state = NRKS_CHECK;

	Unt c = vgetc();
	gotInterruptG = false;
	stateG = save_State;

	if (no_reduce_key_state == NRKS_SET)
		--no_reduce_keys;
	no_reduce_key_state = NRKS_NONE;

	return c;
}

//Handle CTRL-W "": send register contents to the job.
private void
term_paste_register(Unt prev_c) {
	if (add_to_showcmd(prev_c) && add_to_showcmd('"'))
		uiOutFlush();

	term_vgetc();
	clear_showcmd();

	//job finished while waiting for a character
}

//Return true when waiting for a character in the terminal, the cursor of the terminal should be
//displayed.
pub int
terminal_is_active(void) {
	return in_terminal_loop != NULL;
}

//May update the shape of the cursor.
private void
ui_cursor_shape_forced(Boole forced) {
	term_cursor_mode(forced);
}

private void
may_output_cursor_props(void) {
	if (!cursor_color_equal(last_set_cursor_color, desired_cursor_color)
		 || last_set_cursor_shape != desired_cursor_shape
		 || last_set_cursor_blink != desired_cursor_blink
	) {
		cursor_color_copy(OUT &last_set_cursor_color, desired_cursor_color);
		last_set_cursor_shape = desired_cursor_shape;
		last_set_cursor_blink = desired_cursor_blink;
		term_cursor_color(cursor_color_get(desired_cursor_color));
		if (desired_cursor_shape == -1 || desired_cursor_blink == -1)
			//this will restore the initial cursor style, if possible
			ui_cursor_shape_forced(true);
		else
			termSetCursorShape(desired_cursor_shape, desired_cursor_blink);
	}
}

//Set the cursor color and shape, if not last set to these.
private void
may_set_cursor_props(Terminal *term) {
	if (in_terminal_loop == term) {
		cursor_color_copy(OUT &desired_cursor_color, term->tl_cursor_color);
		desired_cursor_shape = term->tl_cursor_shape;
		desired_cursor_blink = term->tl_cursor_blink;
		may_output_cursor_props();
	}
}

//Reset the desired cursor properties and restore them when needed.
private void
prepare_restoreCursor_props(void) {
	cursor_color_copy(OUT &desired_cursor_color, NULL);
	desired_cursor_shape = -1;
	desired_cursor_blink = -1;
	may_output_cursor_props();
}

//vgetc() may not include CTRL in the key when modify_other_keys is set.
//Return the Ctrl-key value in that case.
private Unt
raw_c_to_ctrl(Unt c) {
	if ((modMaskG & MOD_MASK_CTRL) && ((c >= '`' && c <= 0x7f) || (c >= '@' && c <= '_')))
		return c & 0x1f;
	return c;
}

private void
may_toggle_cursor(Terminal *term) {
	if (in_terminal_loop != term)
		return;

	if (term->tl_cursor_visible)
		cursor_on();
	else
		cursor_off();
}

//Convert the decorations of a vterm cell into a Decoration
//TODO get rid of it through type unification
pub Decoration
cellToDecoration(VTermDeco flags, VTermColor fg, VTermColor bg){
	return (Decoration) {
		.fg = fg, .bg = bg, .flags = flags, .hiId = 0
	};
}

private void
set_dirty_snapshot(Terminal* term) {
	term->dirtySnapshot = true;
	if (!term->isNormalMode) {
		//Update the snapshot after 100 msec of not getting updates.
		profile_setlimit(100L, &term->timerDue);
		term->timerSet = true;
	}
}

private int
handle_damage(VTermRect rect, void *user) {
	Terminal *term = (Terminal *)user;

	term->dirtyRowStart = MIN(term->dirtyRowStart, (int)rect.start_row);
	term->dirtyRowEnd = MAX(term->dirtyRowEnd, (int)rect.end_row);
	set_dirty_snapshot(term);
	drawBookLater(term->book, UPD_SOME_VALID);
	return 1;
}

private void
term_scroll_up(Terminal* term, int start_row, int count) {
	Portal* po = NULL;
	int did_curPor = false;
	VTermColor fg, bg;
	VTermDeco cellAttr;

	CLEAR_FIELD(cellAttr);

	while (forAllPortalsAndCurPort(OUT &po, OUT &did_curPor)) {
		if (po->book == term->book) {
			//Set the color to clear lines with.
			vterm_state_get_default_colors(vterm_obtain_state(term->vterm), OUT &fg, OUT &bg);
			Decoration clearDeco = cellToDecoration(cellAttr, fg, bg);
			deleteLinesFromPortal(po, start_row, count, false, false, clearDeco.flags);
		}
	}
}

private int
handle_moverect(VTermRect dest, VTermRect src, void* user) {
	Terminal   *term = (Terminal *)user;
	int      count = src.start_row - dest.start_row;

	//Scrolling up is done much more efficiently by deleting lines instead of
	//redrawing the text. But avoid doing this multiple times, postpone until
	//the redraw happens.
	if (dest.start_col == src.start_col
		 && dest.end_col == src.end_col
		 && dest.start_row < src.start_row)
	 {
		if (dest.start_row == 0)
			 term->postponedScroll += count;
		else
			 term_scroll_up(term, dest.start_row, count);
	 }

	term->dirtyRowStart = MIN(term->dirtyRowStart, (int)dest.start_row);
	term->dirtyRowEnd = MIN(term->dirtyRowEnd, (int)dest.end_row);
	set_dirty_snapshot(term);

	//Note sure if the scrolling will work correctly, let's do a complete redraw later.
	drawBookLater(term->book, UPD_NOT_VALID);
	return 1;
}

private int
handle_movecursor(VTermPos pos, VTermPos, int visible, void *user){
	Terminal* term = (Terminal *)user;
	Portal* po = NULL;
	int did_curPor = false;

	term->cursorPos = pos;
	term->tl_cursor_visible = visible;

	while (forAllPortalsAndCurPort(OUT &po, OUT &did_curPor)) {
		if (po->book == term->book)
			position_cursor(po, &pos);
	}
	if (term->book == curBook && !term->isNormalMode)
		update_cursor(term, term->tl_cursor_visible);

	return 1;
}

private int
handle_settermprop(VTermProp prop, VTermValue* value, void* user) {
	Terminal* term = (Terminal *)user;
	S strval = NULL;

	switch (prop) {
	case VTERM_PROP_TITLE:
		if (disable_vterm_title_for_testing)
			break;
		strval = copySubstr((S)value->string.str, value->string.len);
		if (strval == NULL)
			break;
		eeglFree(term->title);
		//a blank title isn't useful, make it empty, so that "running" is displayed
		if (*skipwhite(strval) == ZERO)
			term->title = NULL;
		//Same as blank
		ei (term->tl_arg0_cmd
			 && STRNCMP(term->tl_arg0_cmd, strval, (int)STRLEN(term->tl_arg0_cmd)) == 0
		)
			term->title = NULL;
			//Empty corrupted data of winpty
		ei (STRNCMP("  - ", strval, 4) == 0)
			term->title = NULL;
		else {
			term->title = strval;
			strval = NULL;
		}
		EE_CLEAR(term->tl_status_text);
		break;

	case VTERM_PROP_CURSORVISIBLE:
		 term->tl_cursor_visible = value->boolean;
		 may_toggle_cursor(term);
		 uiOutFlush();
		 break;

	case VTERM_PROP_CURSORBLINK:
		 term->tl_cursor_blink = value->boolean;
		 may_set_cursor_props(term);
		 break;

	case VTERM_PROP_CURSORSHAPE:
		 term->tl_cursor_shape = value->number;
		 may_set_cursor_props(term);
		 break;

	case VTERM_PROP_CURSORCOLOR:
		strval = copySubstr((S)value->string.str, value->string.len);
		if (strval == NULL)
			break;
		cursor_color_copy(OUT &term->tl_cursor_color, strval);
		may_set_cursor_props(term);
		break;

	case VTERM_PROP_ALTSCREEN:
		//TODO: do anything else?
		term->tl_using_altscreen = value->boolean;
		break;

	default:
		 break;
	}
	eeglFree(strval);

	//Always return 1, otherwise vterm doesn't store the value internally.
	return 1;
}

private void
handleShellResize(void) {
	doResizeG = false;
	shell_resized();
}

//The job running in the terminal resized the terminal.
private int
handle_resize(int rows, int cols, void *user) {
	Terminal   *term = (Terminal *)user;

	term->rows = rows;
	term->cols = cols;
	if (term->vterm_size_changed)
		//Size was set by vterm_set_size(), don't set the portal size.
		term->vterm_size_changed = false;
	else {
		Portal* po;
		FOR_ALL_PORTALS(po) {
			if (po->book == term->book) {
				portSetHeight(rows, po);
				portSetWidth(cols, po);
			}
		}
		drawBookLater(term->book, UPD_NOT_VALID);
	}
	return 1;
}

//If the number of lines that are stored goes over 'termwinscroll' then delete the first 10%.
//"scrollback" points to scrollback or scrollbackPostponed.
//"update_buffer" is true when the buffer should be updated.
private void
limit_scrollback(Terminal *term, ArrayList* scrollback, int update_buffer) {
	if (scrollback->len < p_twsl)
		return;

	int   todo = MAX(p_twsl / 10, scrollback->len - p_twsl);

	for (int i = 0; i < todo; ++i) {
		eeglFree(((ScrollbackLine *)scrollback->c + i)->sb_cells);
		if (update_buffer)
			ml_deleteBufLine(term->book, 1);
	}

	scrollback->len -= todo;
	MEMMOVE(
			scrollback->c, (ScrollbackLine *)scrollback->c + todo, sizeof(ScrollbackLine) * scrollback->len
	);
	if (update_buffer) {
		Portal *curPor_save = curPor;
		Portal *po = NULL;

		term->scrollbackScrolled -= todo;

		FOR_ALL_PORTALS(po) {
			if (po->book == term->book) {
				curPor = po;
				check_cursor();
				whUpdateTopline();
			}
		}
		curPor = curPor_save;
	}
}

//Handle a line that is pushed off the top of the screen.
private int
handle_pushline(int cols, Arr(ScreenCell) cells, void* user) {
	Terminal   *term = (Terminal *)user;
	ArrayList* scrollback;
	int      update_buffer;

	if (term->isNormalMode) {
		//In Terminal-Normal mode the user interacts with the buffer, thus we
		//must not change it. Postpone adding the scrollback lines.
		scrollback = &term->scrollbackPostponed;
		update_buffer = false;
	} else {
		//First remove the lines that were appended before, the pushed line goes above it.
		cleanup_scrollback(term);
		scrollback = &term->scrollback;
		update_buffer = true;
	}

	limit_scrollback(term, scrollback, update_buffer);

	if (ga_grow(scrollback, 1) == FAIL)
		return 0;

	CellDeco* p = NULL;
	int len = 0;
	int i;
	int c;
	int col;
	S text;
	ScrollbackLine   *line;
	ArrayList   ga;
	CellDeco fillDeco = term->cellDeco;

	//do not store empty cells at the end
	for (i = 0; i < cols; ++i) {
		if (cells[i].chars[0] != 0)
			len = i + 1;
		else
			fillDeco = cells[i].deco;
	}

	ga_init2(&ga, 1, 100);
	if (len > 0)
		p = ALLOC_MULT(CellDeco, len);
	if (p) {
		for (col = 0; col < len; col++) {
			if (ga_grow(&ga, MB_MAXBYTES) == FAIL) {
				ga.len = 0;
				break;
			}
			for (i = 0; (c = cells[col].chars[i]) > 0 || i == 0; ++i) {
				ga.len += mb_char2bytes(c == ZERO ? ' ' : c, (S)ga.c + ga.len);
			}
			p[col] = cells[col].deco;
		}
	}
	Unt text_len;
	if (ga_grow(&ga, 1) == FAIL) {
		if (update_buffer)
			text = u8"";
		else
			text = copyStr(u8"");
		text_len = 0;
	} else {
		text = ga.c;
		text_len = ga.len;
		*(text + text_len) = ZERO;
	}
	if (update_buffer)
		add_scrollback_line_to_buffer(term, text, text_len);

	line = (ScrollbackLine *)scrollback->c + scrollback->len;
	line->cols = len;
	line->sb_cells = p;
	line->sb_fillDeco = fillDeco;
	if (update_buffer) {
		line->sb_text = NULL;
		++term->scrollbackScrolled;
		ga_clear(&ga);  //free the text
	} else {
		line->sb_text = text;
		ga_init(&ga);  //text is kept in scrollbackPostponed
	}
	++scrollback->len;
	return 0; //ignored
}

//Called when leaving Terminal-Normal mode: deal with any scrollback that was
//received and stored in scrollbackPostponed.
private void
handle_postponed_scrollback(Terminal *term) {

	if (term->scrollbackPostponed.len == 0)
		return;
	lo("Moving postponed scrollback to scrollback");

	//First remove the lines that were appended before, the pushed lines go above it.
	cleanup_scrollback(term);

	for (int i = 0; i < term->scrollbackPostponed.len; ++i) {
		ScrollbackLine* pp_line;

		if (ga_grow(&term->scrollback, 1) == FAIL)
			break;
		pp_line = (ScrollbackLine *)term->scrollbackPostponed.c + i;

		S text = pp_line->sb_text;
		if (text == NULL)
			 text = u8"";
		add_scrollback_line_to_buffer(term, text, (int)STRLEN(text));
		eeglFree(pp_line->sb_text);

		ScrollbackLine* line = (ScrollbackLine *)term->scrollback.c + term->scrollback.len;
		line->cols = pp_line->cols;
		line->sb_cells = pp_line->sb_cells;
		line->sb_fillDeco = pp_line->sb_fillDeco;
		line->sb_text = NULL;
		++term->scrollbackScrolled;
		++term->scrollback.len;
	}

	ga_clear(&term->scrollbackPostponed);
	limit_scrollback(term, &term->scrollback, true);
}

private VTermScreenCallbacks screen_callbacks = {
	handle_damage,      //damage
	handle_moverect,      //moverect
	handle_movecursor,      //movecursor
	handle_settermprop,      //settermprop
	handle_resize,      //resize
	handle_pushline,      //sb_pushline
	NULL,         //sb_popline
	NULL         //sb_clear
};

//Do the work after the channel of a terminal was closed. Must be called only when updating_screen
//is false. Returns true when a buffer was closed (list of terminals may have changed).
private int
term_after_channel_closed(Terminal* term) {
	 //Unless in Terminal-Normal mode: clear the vterm.
	if (!term->isNormalMode) {
		int   fnum = term->book->fiNum;

		cleanup_vterm(term);

		if (term->tl_finish == TL_FINISH_CLOSE) {
			AutocommSave aco;
			int do_set_locked = term->book->countPortals == 0;
			Portal* po = NULL;

			//If this was a terminal in a popup portal, go back to the previous portal.
			if (portalIsPopup(curPor) && curBook == term->book) {
				po = curPor;
				if (portalIsValid(prevPor))
					 enterPortal(prevPor, false);
			} else
				//If this is the last normal portal: exit Eegl.
				if (term->book->countPortals > 0 && onlyOnePortal()) {
					Invocation invo;
					CLEAR_FIELD(invo);
					c_quit(&invo);
					return true;
				}

			//++close or term_finish == "close"
			lo("terminal job finished, closing portal");
			auCommPrepareBook(&aco, term->book);
			if (curBook == term->book) {
				//Avoid closing the portal if we temporarily use it.
				if (is_autoCommPort(curPor))
					do_set_locked = true;
				if (do_set_locked)
					curPor->locked = true;
				do_bufdel(DOBOOK_WIPE, u8"", 1, fnum, fnum, false);
				if (do_set_locked)
					 curPor->locked = false;
				auCommRestoreBook(&aco);
			}
			if (po)
				popup_close_with_retval(po, 0);
			return true;
		}
		if (term->tl_finish == TL_FINISH_OPEN && term->book->countPortals == 0) {
			S comm = term->openComm ? term->openComm : u8"botright sbuf %d";
			Unt len = STRLEN(comm) + 50;
			S buf = alloc(len);

			lo("terminal job finished, opening portal");
			eeSnprintf(buf, len, comm, fnum);
			executeCommLine(buf);
			eeglFree(buf);
		} else
			lo("terminal job finished");
	}

	drawBookAndStatusLater(term->book, UPD_NOT_VALID);
	return false;
}

//Called when a channel is going to be closed, before invoking the close callback.
pub void
term_channel_closing(Channel* ch) {
	for (Terminal* term = fstTermP; term; term = term->next) {
		if (term->job == motChannelGetJob(ch) && !term->isChannelClosed)
			term->isChannelClosing = true;
	}
}

//Called when a channel has been closed. If this was a terminal portal's chan, then finish it up
pub void
term_channel_closed(Channel* ch) {
	Terminal* term;
	Terminal* next_term;
	int did_one = false;

	for (term = fstTermP; term; term = next_term) {
		next_term = term->next;
		if (term->job == motChannelGetJob(ch) && !term->isChannelClosed) {
			term->isChannelClosed = true;
			did_one = true;

			EE_CLEAR(term->title);
			EE_CLEAR(term->tl_status_text);

			if (updating_screen) {
				//Cannot open or close portals now.  Can happen when 'lazyredraw' is set.
				term->isChannelRecentlyClosed = true;
				continue;
			}

			if (term_after_channel_closed(term))
				next_term = fstTermP;
		}
	}

	if (did_one) {
		redraw_statuslines();

		//Need to break out of vgetc().
		ins_char_typebuf(K_IGNORE, 0);
		typebuf_was_filled = true;
	}
}

//To be called after resetting updating_screen: handle any terminal where the channel was closed.
pub void
term_check_channel_closed_recently(void) {
	Terminal* next_term;

	for (Terminal* term = fstTermP; term; term = next_term) {
		next_term = term->next;
		if (term->isChannelRecentlyClosed) {
			term->isChannelRecentlyClosed = false;
			if (term_after_channel_closed(term))
				//start over, the list may have changed
				next_term = fstTermP;
		}
	}
}

//Fill one screen line from a line of the terminal. Advance "pos" to past the last column.
private void
term_line2screenline(VTermScreen* screen, VTermPos* pos, Unt max_col) {
	int off = screen_get_current_line_off();
	for (pos->col = 0; pos->col < max_col; pos->col++, off++) {
		ScreenCell cell;
		if (vterm_screen_get_cell(screen, *pos, OUT &cell) == 0)
			CLEAR_FIELD(cell);

		drawMsgSetCharAtOffset(cell.chars[0], off, cell);
	}
}

//Handles a "drop" command from the job in the terminal. "item" is the file name,
//"item->next" may have options.
private void
handle_drop_command(ListItem* item) {
	S fname = tv_get_string(&item->c);
	ListItem* opt_item = item->next;
	Portal* po;
	Tab* tp;
	Invocation   invo;
	Byte* tofree = NULL;

	int bufnr = bookOpen(fname, BLN_LISTED | BLN_NOOPT);
	FOR_ALL_TAB_PORTALS(tp, po) {
		if (po->book->fiNum == bufnr) {
			 //buffer is in a portal already, go there
			 goto_tab_port(tp, po);
			 return;
		}
	}

	CLEAR_FIELD(invo);

	if (opt_item && opt_item->c.tag == VAR_BAG && opt_item->c.bag != NULL) {
		Bag* dict = opt_item->c.bag;
		S p = bagGetString(dict, tConst("bad"), false);
		if (p)
			get_bad_opt(p, &invo);

		if (bagHasKey(dict, tConst("bin")))
			 invo.force_bin = FORCE_BIN;
		if (bagHasKey(dict, tConst("binary")))
			 invo.force_bin = FORCE_BIN;
		if (bagHasKey(dict, tConst("nobin")))
			 invo.force_bin = FORCE_NOBIN;
		if (bagHasKey(dict, tConst("nobinary")))
			 invo.force_bin = FORCE_NOBIN;
	}

	//open in new portal, like ":split fname"
	if (!invo.comm)
		invo.comm = u8"split";
	invo.arg = fname;
	invo.id = C_split;
	c_splitview(&invo);

	eeglFree(tofree);
}

//Return true if "func" starts with "pat" and "pat" isn't empty.
private int
is_permitted_term_api(S func, S pat) {
	return pat != NULL && *pat != ZERO && STRNICMP(func, pat, STRLEN(pat)) == 0;
}

//Handles a function call from the job running in a terminal.
//"item" is the function name, "item->next" has the arguments.
private void
handle_call_command(Terminal* term, Channel* channel, ListItem* item) {
	Var argvars[2];
	Var returnVar;
	FnExe funcexe;

	if (item->next == NULL) {
		ch_log(channel, "Missing function arguments for call");
		return;
	}
	S func = tv_get_string(&item->c);

	if (!is_permitted_term_api(func, term->tl_api)) {
		ch_log(channel, "Unpermitted function: %s", func);
		return;
	}

	argvars[0].tag = VAR_NUMBER;
	argvars[0].number = term->book->fiNum;
	argvars[1] = item->next->c;
	CLEAR_FIELD(funcexe);
	funcexe.fe_firstline = 1L;
	funcexe.fe_lastline = 1L;
	funcexe.fe_evaluate = true;
	if (call_func(func, -1, &returnVar, 2, argvars, &funcexe) == OK) {
		clearVar(&returnVar);
		ch_log(channel, "Function %s called", func);
	} else
		ch_log(channel, "Calling function %s failed", func);
}

//URL decoding (also know as Percent-encoding).
//
//Note this function currently is only used for decoding shell's OSC 7 escape sequence which we
//can assume all bytes are valid UTF-8 bytes. Thus we don't need to deal with invalid UTF-8
//encoding bytes like 0xfe, 0xff.
private Unt
url_decode(const char *src, const Unt len, S dst) {
	Unt i = 0, j = 0;

	while (i < len) {
		if (src[i] == '%' && i + 2 < len) {
			 dst[j] = hexhex2nr((S)&src[i + 1]);
			 j++;
			 i += 3;
		} else {
			 dst[j] = src[i];
			 i++;
			 j++;
		}
	}
	dst[j] = '\0';
	return j;
}

//Sync terminal buffer's cwd with shell's pwd with the help of OSC 7.
//
//The OSC 7 sequence has the format of "\033]7;file://HOSTNAME/CURRENT/DIR\033\\"
//and what VTerm provides via VTermStringFragment is "file://HOSTNAME/CURRENT/DIR"
private void
sync_shell_dir(ArrayList* gap) {
	int offset = 7;  //len of "file://" is 7
	char* pos = (char *)gap->c + offset;
	S new_dir;

	//remove HOSTNAME to get PWD
	for (; offset < (int)gap->len && *pos != '/'; ++offset, ++pos )
		{}

	if (offset >= (int)gap->len) {
		showErrFmtMsg(_(e_failed_to_extract_pwd_from_str_check_your_shell_config), gap->c);
		return;
	}

	new_dir = alloc(gap->len - offset + 1);
	url_decode(pos, gap->len-offset, new_dir);
	changedir_func(new_dir, CDSCOPE_WINDOW);
	eeglFree(new_dir);
}

//Called by libvterm when it cannot recognize an OSC sequence. We recognize a terminal API command
private int
parse_osc(int command, VTermStringFragment frag, void *user) {
	Terminal* term = (Terminal *)user;
	JsReader reader;
	Var   tv;
	Channel* channel = term->job ? motJobGetChannel(term->job) : null;
	ArrayList* gap = &term->oscBuilder;

	//We recognize only OSC 5 1 ; {command}
	if (command != 51)
		return 0;

	//Concatenate what was received until the final piece is found.
	if (ga_grow(gap, (int)frag.len + 1) == FAIL) {
		ga_clear(gap);
		return 1;
	}
	MEMMOVE((char *)gap->c + gap->len, frag.str, frag.len);
	gap->len += (int)frag.len;
	if (!frag.final)
		return 1;

	((char *)gap->c)[gap->len] = 0;

	if (command == 7) {
		sync_shell_dir(gap);
		ga_clear(gap);
		return 1;
	}

	reader.js_buf = gap->c;
	reader.js_fill = NULL;
	reader.js_used = 0;
	if (json_decode(OUT &tv, &reader) == OK && tv.tag == VAR_LIST && tv.list != NULL) {
		ListItem *item = tv.list->first;

		if (!item)
			ch_log(channel, "Missing command");
		else {
			S comm = tv_get_string(&item->c);

			//Make sure an invoked command doesn't delete the buffer (and the
			//terminal) under our fingers.
			++term->book->locked;

			item = item->next;
			if (!item)
				ch_log(channel, "Missing argument for %s", comm);
			ei (STRCMP(comm, "drop") == 0)
				handle_drop_command(item);
			ei (STRCMP(comm, "call") == 0)
				handle_call_command(term, channel, item);
			else
				ch_log(channel, "Invalid command received: %s", comm);
			 --term->book->locked;
		}
	} else
		ch_log(channel, "Invalid JSON received");

	ga_clear(gap);
	clearVar(&tv);
	return 1;
}

//Called when we cannot recognize a CSI sequence. We recognize the portal position report.
private int
parse_csi(
	S,
	long args[],
	int argcount,
	S,
	Byte command,
	void* user
){
	Terminal* term = (Terminal *)user;
	int len;
	int x = 0;
	int y = 0;
	Portal* po;

	//We recognize only CSI 13 t
	if (command != 't' || argcount != 1 || args[0] != 13)
		return 0; //not handled

	//When getting the portal position is not possible or it fails it results in 0/0.
	(void)uiGetPortPos(&x, &y, (Long)100);

	FOR_ALL_PORTALS(po) {
		if (po->book == term->book)
			break;
	}
	if (po) {
		 //We roughly estimate the position of the terminal portal inside
		 //the Eegl portal by assuming a 10 x 7 character cell.
		 x += po->windowCol * 7;
		 y += po->windowRow * 10;
	}

	Byte buf[100];
	len = eeSnprintf(buf, 100, "\x1b[3;%d;%dt", x, y);
	channel_send(motJobGetChannel(term->job), get_tty_part(term), buf, len, NULL);
	return 1;
}

private VTermStateFallbacks state_fallbacks = {
	NULL,      //control
	parse_csi,      //csi
	parse_osc,      //osc
	NULL,      //dcs
	NULL,      //apc
	NULL,      //pm
	NULL      //sos
};

//Use Eegl's allocation functions for vterm so profiling works.
private void *
vterm_malloc(Unt size) {
	//make sure that the length is not zero
	return allocZeroed(size == 0 ? 1L : size);
}

private void
vterm_memfree(void *ptr) {
	eeglFree(ptr);
}

private VTermAllocatorFunctions vterm_allocator = {
	&vterm_malloc,
	&vterm_memfree
};

//Create a new vterm and initialize it. Return FAIL when out of memory.
private int
create_vterm(Terminal* term, int rows, int cols) {
	VTermValue       value;

	VTerm* vterm = vterm_new_with_allocator(rows, cols, &vterm_allocator);
	term->vterm = vterm;

	//Allocate screen and state here, so we can bail out if that fails.
	VTermState* state = vterm_obtain_state(vterm);
	VTermScreen* screen = vterm_obtain_screen(vterm);
	if (state == NULL || screen == NULL) {
		vterm_free(vterm);
		return FAIL;
	}

	vterm_screen_set_callbacks(screen, &screen_callbacks, term);

	vterm_state_set_default_colors(state, term->cellDeco.fg, term->cellDeco.bg);

	//Required to initialize most things.
	vterm_screen_reset(screen, 1); //hard reset

	//Allow using alternate screen.
	vterm_screen_enable_altscreen(screen, 1);

	//Do not use a blinking cursor. In an xterm this causes the cursor to blink if it's blinking in
	//the xterm. For Portals we respect the system wide setting.
	value.boolean = 0;
	vterm_state_set_termprop(state, VTERM_PROP_CURSORBLINK, &value);
	vterm_state_set_unrecognized_fallbacks(state, &state_fallbacks, term);

	return OK;
}

//Called when option 'liteTheme' was set, or when any hilite is changed.
pub void
term_update_colors_all(void) {
	Terminal* term;

	FOR_ALL_TERMS(term) {
		if (!term->vterm)
			continue;
		vterm_state_set_default_colors(
			vterm_obtain_state(term->vterm), term->cellDeco.fg, term->cellDeco.bg
		);
	}
}

//Return the text to show for the book name and status.
pub S
term_get_status_text(Terminal* term) {
	if (term->tl_status_text)
		return term->tl_status_text;

	S txt;
	if (term->isNormalMode) {
		if (term_job_running(term))
			 txt = (S)_("Terminal");
		else
			 txt = (S)_("Terminal-finished");
	} ei (term->title != NULL)
		txt = term->title;
	ei (term_none_open(term))
		txt = (S)_("active");
	ei (term_job_running(term))
		txt = (S)_("running");
	else
		txt = (S)_("finished");
	S fname = bookGetFname(term->book);
	Unt len = 9 + STRLEN(fname) + STRLEN(txt);
	term->tl_status_text = alloc(len);
	if (term->tl_status_text != NULL)
		eeSnprintf(term->tl_status_text, len, "%s [%s]", fname, txt);
	return term->tl_status_text;
}

//Clear the cached value of the status text.
pub void
term_clear_status_text(Terminal* term) {
	EE_CLEAR(term->tl_status_text);
}

private void
dump_term_color(FILE* fd, VTermColor color) {
	int index = color + 1;
	fprintf(fd, "%d", index);
}

//Called when a dump is corrupted.  Put a breakpoint here when debugging.
private void
dump_is_corrupt(ArrayList* gap) {
	ga_concat(gap, u8"CORRUPT");
}

private void
append_cell(ArrayList* gap, CellDeco* cell) {
	if (ga_grow(gap, 1) == FAIL)
		return;

	*(((CellDeco *)gap->c) + gap->len) = *cell;
	++gap->len;
}

//Read the dump file from "fd" and append lines to the current buffer.
//Return the cell width of the longest line.
private Unt
read_dump_file(FILE *fd, VTermPos* cursor_pos) {
	ArrayList       ga_text;
	ArrayList       ga_cell;
	Byte* prev_char = NULL;
	char decoFlags = 0;
	CellDeco       cell;
	CellDeco       empty_cell;
	int          max_cells = 0;

	ga_init2(&ga_text, 1, 90);
	ga_init2(&ga_cell, sizeof(CellDeco), 90);
	CLEAR_FIELD(cell);
	CLEAR_FIELD(empty_cell);
	cursor_pos->row = SHORT;
	cursor_pos->col = SHORT;

	Unt c = fgetc(fd);
	for (;;) {
		if (c == (Unt)EOF)
			 break;
		if (c == '\r') {
			//DOS line endings?  Ignore.
			c = fgetc(fd);
		} ei (c == '\n') {
			//End of a line: append it to the buffer.
			if (ga_text.c == NULL)
				dump_is_corrupt(&ga_text);
			 ga_text.len = 0;

			 c = fgetc(fd);
		} ei (c == '|' || c == '>') {
			int prev_len = ga_text.len;

			if (c == '>') {
				if (cursor_pos->row != SHORT)
					dump_is_corrupt(&ga_text);   //duplicate cursor
				cursor_pos->col = ga_cell.len;
			}

			//normal character(s) followed by "+", "*", "|", "@" or NL
			c = fgetc(fd);
			if (c != (Unt)EOF)
				ga_append(&ga_text, c);
			for (;;) {
				c = fgetc(fd);
				if (c == '+' || c == '*' || c == '|' || c == '>' || c == '@' || c == (Unt)EOF || c == '\n')
					break;
				ga_append(&ga_text, c);
			}

			//save the character for repeating it
			eeglFree(prev_char);
			if (ga_text.c)
				prev_char = copySubstr(((S)ga_text.c) + prev_len, ga_text.len - prev_len);

			if (c == '@' || c == '|' || c == '>' || c == '\n') {
				//use all decorations from previous cell
			} ei (c == '+') {
				int is_bg;

				c = fgetc(fd);
				if (c == '&') {
					//use same deco as previous cell
					c = fgetc(fd);
				} ei (SAFE_isdigit(c)) {
					//get the decimal decoration
					decoFlags = 0;
					while (SAFE_isdigit(c)) {
						decoFlags = decoFlags * 10 + (c - '0');
						c = fgetc(fd);
					}
					cell.flags = decoFlags;

					//is_bg == 0: fg, is_bg == 1: bg
					for (is_bg = 0; is_bg <= 1; ++is_bg) {
						if (c == '&') {
						   //use same color as previous cell
						   c = fgetc(fd);
						} else  {
						   if (!SAFE_isdigit(c))
						      dump_is_corrupt(&ga_text);
						   int index = 0;
						   while (SAFE_isdigit(c)) {
						      index = index * 10 + (c - '0');
						      c = fgetc(fd);
						   }
						   if (is_bg) {
						      cell.bg = index;
						    } else {
						      cell.fg = index;
						   }
						}
					}
				} else
					dump_is_corrupt(&ga_text);
			} else
				dump_is_corrupt(&ga_text);

			append_cell(&ga_cell, &cell);
		} ei (c == '@') {
			if (prev_char == NULL)
				dump_is_corrupt(&ga_text);
			else {
				int count = 0;

				//repeat previous character, get the count
				for (;;) {
					c = fgetc(fd);
					if (!SAFE_isdigit(c))
						break;
					count = count * 10 + (c - '0');
				}

				while (count-- > 0) {
					ga_concat(&ga_text, prev_char);
					append_cell(&ga_cell, &cell);
				}
			}
		} else {
			dump_is_corrupt(&ga_text);
			c = fgetc(fd);
		}
	}

	if (ga_text.len > 0) {
		//trailing characters after last NL
		dump_is_corrupt(&ga_text);
		ga_append(&ga_text, ZERO);
		ml_append(curBook->mem.lineCount, ga_text.c, ga_text.len, false);
	}

	ga_clear(&ga_text);
	ga_clear(&ga_cell);
	eeglFree(prev_char);

	return max_cells;
}

//Return an allocated string with at least "text_width" "=" characters and
//"fname" inserted in the middle.
private S
get_separator(int text_width, S fname) {
	int width = MAX(text_width, (int)curPor->width);
	S p = fname;
	int       i;
	Unt  off;

	S textline = alloc(width + (int)STRLEN(fname) + 1);
	if (!textline)
		return NULL;

	int fname_size = eeglStrSize(fname);
	if (fname_size < width - 8) {
		//enough room, don't use the full portal width
		width = MAX(text_width, fname_size + 8);
	} ei (fname_size > width - 8) {
		//full name doesn't fit, use only the tail
		p = fiGetShortFiName(fname);
		fname_size = eeglStrSize(p);
	}
	//skip characters until the name fits
	while (fname_size > width - 8) {
		p += utfCharLen(p);
		fname_size = eeglStrSize(p);
	}

	for (i = 0; i < (width - fname_size) / 2 - 1; ++i)
		textline[i] = '=';
	textline[i++] = ' ';

	STRCPY(textline + i, p);
	off = STRLEN(textline);
	textline[off] = ' ';
	for (i = 1; i < (width - fname_size) / 2; ++i)
		textline[off + i] = '=';
	textline[off + i] = ZERO;

	return textline;
}

private int
get_row_number(Var *tv, Terminal *term) {
	if (tv->tag == VAR_STRING && tv->string && STRCMP(tv->string, ".") == 0)
		return term->cursorPos.row;
	return (int)tv_get_number(tv) - 1;
}

//"term_list()" function
pub void
f_term_list(Arr(Var), Var* returnVar) {
	if (!fstTermP)
		return;

	allocReturnList(returnVar);
	List* l = returnVar->list;
	Terminal* term;
	FOR_ALL_TERMS(term) {
		if (term->book && list_append_number(l, (Long)term->book->fiNum) == FAIL)
			return;
	}
}

//Called when a channel has sent all the lines to a terminal.
//Send a CTRL-D to mark the end of the text.
pub void
term_send_eof(Channel* ch) {
	Terminal* term;
	FOR_ALL_TERMS(term) {
		if (term->job == motChannelGetJob(ch)) {
			if (term->tl_eof_chars != NULL) {
				channel_send(ch, PART_IN, term->tl_eof_chars, (int)STRLEN(term->tl_eof_chars), NULL);
				channel_send(ch, PART_IN, u8"\r", 1, NULL);
			}
		}
	}
}

///////////////////////////////////////
//Create a new terminal of "rows" by "cols" cells. Start job for "cmd".
//Store the pointers in "term". When "argv" is not NULL then "argvar" is not used. OK or FAIL.
private int
initSubtermAndJob(
	Terminal* term,
	Var* argvar,
	Multistring* argv,
	JobOptions* opt,
	JobOptions*
) {
	term->tl_arg0_cmd = NULL;

	if (create_vterm(term, term->rows, term->cols) == FAIL)
		return FAIL;

	//This may change a string in "argvar".
	term->job = startJob(argvar, argv, opt, &term->job);
	if (term->job)
		incRefCount(term->job);

	return term->job && motJobGetChannel(term->job) && motJobGetStatus(term->job) != JOB_FAILED
		? OK : FAIL;
}

private int
create_pty_only(Terminal* term, JobOptions* opt) {
	if (create_vterm(term, term->rows, term->cols) == FAIL)
		return FAIL;

	term->job = job_alloc();
	incRefCount(term->job);

	//behave like the job is already finished
	motJobSetStatus(term->job, JOB_FINISHED);

	return mch_create_pty_channel(term->job, opt);
}

//Free the terminal emulator part of "term".
private void
term_free_vterm(Terminal* term) {
	if (term->vterm)
		vterm_free(term->vterm);
	term->vterm = NULL;
}

pub Job*
term_getjob(Terminal* term) {
	return term ? term->job : NULL;
}

private void
prepare_to_exit(void) {
	//Ignore SIGHUP, because a dropped connection causes a read error, which
	//makes Eegl exit and then handling SIGHUP causes various reentrance problems.
	motSignalHandler(SIGHUP, SIG_IGN);

	drawMoveCursor((int)visibleRowsG - 1, 0);

	//Switch terminal mode back now, so messages end up on the "normal" screen (if
	//there are two screens)
	termSetMode(TMODE_COOK);
	uiCloseAlternateScreen();
	uiOutFlush();
}

//Preserve files and exit. When called ioBuffG must contain a message.
//NOTE: This may be called from deathtrap() in a signal handler, so avoid unsafe
//functions, such as allocating memory.
pub void
uiPreserveFilesAndExit(void) {
	prepare_to_exit();

	//Setting this will prevent free() calls. That avoids calling free()
	//recursively when free() was invoked with a bad pointer.
	really_exiting = true;

	out_str(ioBuffG);
	drawResetCursorPosition();          //don't know where cursor is now
	uiOutFlush();

	bookCloseUnmodifiedMemfiles();      //close all not-modified books

	Book* book;
	FOR_ALL_BOOKS(book) {
		if (!bookNoFname(book)) {
			OUT_STR("Eegl: preserving files...\r\n");
			drawResetCursorPosition();    //don't know where cursor is now
			uiOutFlush();
			ml_sync_all(false, false);    //preserve all swap files
			break;
		}
	}

	bookCloseAllMemfiles(false);       //close all memfiles, without deleting

	OUT_STR("Eegl: Finished.\r\n");

	exitEegl(1);
}

//Wait "msec" milliseconds until a character is available from file descriptor "fd".
//"msec" == 0 will check for characters once.
//"msec" == -1 will block until a character is available.
//Or when a Linux GPM mouse event is waiting. Or when a clientserver message is on the queue.
//"interrupted" (if not NULL) is set to true when no character is available
//but something else needs to be done.
pub int
uiRealWaitForChar(int fd, Long msec, OUT Boole* interrupted) {
	static Boole busy = false;

	//Remember at what time we started, so that we know how much longer we
	//should wait after being interrupted.
	Long start_msec = msec;
	TimeSpec start;
	if (msec > 0)
		timespec_get(OUT &start, TIME_UTC);

	//Handle being called recursively. This may happen for the session
	//manager stuff, it may save the file, which does a breakcheck.
	if (busy)
		return 0;

	int result;
	for (;;) {
		int finished = true; //default is to 'loop' just once

		//each channel may use in, out and err
		PollFd fds[6 + 3 * MAX_OPEN_CHANNELS];
		int nfd;
		int towait = (int)msec;

		fds[0].fd = fd;
		fds[0].events = POLLIN;
		nfd = 1;
		nfd = motChannelPollSetup(nfd, fds, &towait);

		if (interrupted)
			*interrupted = false;

		int ret = poll(fds, nfd, towait);

		result = ret > 0 && (fds[0].revents & POLLIN);
		if (result == 0 && interrupted && ret > 0)
			 *interrupted = true;

		//also call when ret == 0, we may be polling a keep-open channel
		if (ret >= 0)
			 motPollCheck(ret, fds);

		if (finished || msec == 0)
			break;

		//We're going to loop around again, find out for how long
		if (msec > 0) {
			//Compute remaining wait time.
			msec = start_msec - motElapsedMs(start);
			if (msec <= 0)
				break;   //waited long enough
		}
	}

	return result;
}

//Write s[len] to the screen (stdout).
private void
mch_write(S s, int len) {
	(void)write(1, (char *)s, len);
	if (p_wd > 0)      //Unix is too fast, slow down a bit more
		uiRealWaitForChar(read_cmd_fd, p_wd, null);
}

//Called when Eegl is going to sleep or execute a shell command. We can't respond to requests for
//the X or Wayland selections. Lose them, otherwise other applications will hang.
//Wayland users must have a clipboard manager to replicate such behavior.
//private void
//lose_clipboard(void){
//  if (clipboard.owned) {
//     clip_lose_selection(&clipboard);
//  }
//}

//Return true if the input comes from a terminal, false otherwise.
pub int
mch_input_isatty(void) {
	if (isatty(read_cmd_fd))
		return true;
	return false;
}

//}}}
//{{{terminals
//{{{terminal state:

#define TPUTSFUNCAST (int (*)(int))

//Size of the buffer used for tgetent().  Unfortunately this is largely
//undocumented, some systems use 1024.  Using a buffer that is too small
//causes a buffer overrun and a crash.  Use the maximum known value to stay
//on the safe side.
#define TBUFSZ 2048      //buffer size for termcap entry

//start of keys that are not directly used by Eegl but can be mapped
#define BT_EXTRA_KEYS   0x101


#if 0  //Change to 1 to enable ch_log() calls for termresponse debugging.
# define DEBUG_TERMRESPONSE
# define LOG_TR1(str) \
		lo("TermResp: %s " str, \
			mustRedrawG == UPD_NOT_VALID ? "NV" \
			: mustRedrawG == UPD_CLEAR ? "CL" : "  ")
# define LOG_TRN(fmt,...) \
		lo("TermResp: %s " fmt, \
			mustRedrawG == UPD_NOT_VALID ? "NV" \
			: mustRedrawG == UPD_CLEAR ? "CL" : "  ", __VA_ARGS__)
#else
# define LOG_TR1(str) do { /**/ } while (0)
# define LOG_TRN(fmt,...) do { /**/ } while (0)
#endif

private S invoke_tgetent(S , S );

#define TERMREQUEST_INIT {STATUS_GET, -1}

//Request Cursor position report:
private TermRequest u7_status = TERMREQUEST_INIT;

//Request xterm compatibility check:
private TermRequest xcc_status = TERMREQUEST_INIT;

//Request cursor blinking mode report:
private TermRequest cursorBlinkingRequestS = TERMREQUEST_INIT;

//Request cursor style report:
private TermRequest cursorStyleRequestS = TERMREQUEST_INIT;

//Request window's position report:
private TermRequest winPositionRequestS = TERMREQUEST_INIT;

private TermRequest* requestsP[] = {
	&u7_status,
	&xcc_status,
	&cursorBlinkingRequestS,
	&cursorStyleRequestS,
	&winPositionRequestS
};

//The t_8u code may default to a value but get reset when the term response is
//received.  To avoid redrawing too often, only redraw when t_8u is not reset
//and it was supposed to be written.  Unless t_8u was set explicitly.
//false -> don't output t_8u yet
//MAYBE -> tried outputting t_8u while false
//OK    -> can write t_8u
private int write_t_8u_state = false;

pub extern char *UP, *BC, PC; //in termcap.h

# define TGETENT(b, t)   tgetent((char *)(b), (char *)(t))
private S eeTgetstr(S s, Byte **pp);

private int focus_state = MAYBE; //true if the Eegl window has focus

//When the cursor shape was detected these values are used:
//1: block, 2: underline, 3: vertical bar
private int initial_cursor_shape = 0;

//The blink flag from the style response may be inverted from the actual
//blinking state, xterm XORs the flags.
private int initial_cursor_shape_blink = false;

//The blink flag from the blinking-cursor mode response
private int initial_cursor_blink = false;

//}}}
//{{{terminfo: The builtin terminfo entries.

//Reset all text attributes (like colors, boldness, or background shades) back to the terminal's
//default settings.
//private S resetDecorationsCode = u8"\033[0m";

//Additions for using the Kitty keyboard protocol.
private TinfoEntry builtin_kitty[] = {SMAP1((S),
	"\033[=1;1u", KS_CTI, //t_TI enables the kitty keyboard protocol.
	"\033[?u", KS_CRK,    //t_RK requests the kitty keyboard protocol state
	"\033[>4;m\033[=0;1u", KS_CTE //t_TE also disables modifyOtherKeys, because t_TI from
						                     //xterm may already have been used.
)};

private TinfoEntry special_term[] = {
	//These are printf strings, not terminal codes.
	{u8"\033[%dm", (Unt)KS_CF},
	{null, (Unt)KS_NAME}  //end marker
};

//Return true if "name" looks like some xterm name.
//This matches "xterm.*", thus "xterm-256color", "xterm-kitty", etc.
//Do not consider "xterm-kitty" an xterm, it is not fully xterm compatible,
//using the "xterm-kitty" terminfo entry should work better.
//Seiichi Sato mentioned that "mlterm" works like xterm.
private int
isEeglXterm(S name) {
	if (!name)
		return false;
	return (
		  (STRNICMP(name, "xterm", 5) == 0 && STRNICMP(name, "xterm-kitty", 11) != 0)
		|| STRNICMP(name, "nxterm", 6) == 0
		|| STRNICMP(name, "kterm", 5) == 0
		|| STRNICMP(name, "mlterm", 6) == 0
		|| STRNICMP(name, "rxvt", 4) == 0
		|| STRNICMP(name, "screen.xterm", 12) == 0
		|| STRCMP(name, "builtin_xterm") == 0
	);
}

//}}}
//{{{terminfo parsing

//This parses both the traditional ncurses terminfo format (starting
//with the bytes C<1A 01>) and the newer "wide integer" format (starting with the bytes C<1E 02>).


//The terminfo file format (as used by ncurses)
//In the following description, these data type representations are assumed:
//Byte, bool, 16-bit integer in little-endian format, C ASCII strings.

//-----Standard capabilities
//A terminfo file starts with a 12 byte header, consisting of 6 ints:
//MAGIC The number 282 (stored in the file as [1A 01]).
//NAME_SIZE The size (in bytes) of the name section.
//BOOL_COUNT The number of entries in the bool section.
//NUM_COUNT The number of entries in the num section.
//STRING_COUNT The number of entries in the string section.
//TABLE_SIZE The size (in bytes) of the string table.

//Data

//To make sense of the stored data, you need to know that there is a fixed number of
//bool/num/string capabilities each, and that they have a fixed order. So if a terminfo file
//wanted to set the third num capability to 4 and leave the first/second num capabilities
//unspecified, it would fill its num section with { -1, -1, 4 }.

//The name section

//The name section contains a (NUL-terminated) string with one or more parts separated by | (pipe).
//The first part is the primary name of the terminal; the last part is a human-readable
//description. The middle parts should be other names for the terminal. All parts except for the
//last should contain lowercase letters only.

//The bool section
//The bool section consists of I<BOOL_COUNT> bytes, each representing a boolean value.

//Interlude: padding
//If NAME_SIZE + BOOL_COUNT is not an even number, a padding byte is inserted here.

//The num section

//The num section consists of NUM_COUNT ints. A value of {FF FF} indicates that
//the corresponding numeric capability is missing.

//The string section

//The string section consists of STRING_COUNT ints. A value of {FF FF} indicates
//that the corresponding string capability is missing. Any other value is an
//offset from the beginning of the string table.

//The string table

//The string table consists of TABLE_SIZE bytes. It stores the data for
//string capabilities. Each entry in the string section specifies the byte at
//which the corresponding string starts; the end of a string is marked by a NUL byte.

//-----Extended capabilities

//In addition to the standard capabilities described above, ncurses supports
//user-defined capabilities with arbitrary names. If any of these are present,
//instead of the end of the file an extended header follows after the main data.

//Header
//The extended header consists of possibly a padding byte and 5 ints.

//Interlude: padding
//If the standard part of the file contains an odd number of bytes, a padding
//byte is inserted here.

//EXT_BOOL_COUNT The number of entries in the extended bool section.
//EXT_NUM_COUNT The number of entries in the extended num section.
//EXT_STRING_COUNT The number of entries in the extended string section.
//EXT_OFFSET_COUNT The number of entries in the string table.
//NB: The ncurses code for writing terminfo files calculates this as
//EXT_BOOL_COUNT + EXT_NUM_COUNT + EXT_STRING_COUNT + EXT_STRING_COUNT (one entry for each
//capability name plus one entry for each string value). The ncurses code for reading terminfo
//files ignores this field.

//EXT_TABLE_SIZE The size (in bytes) of the extended string table.

//Data

//The extended bool section

//The extended bool section consists of EXT_BOOL_COUNT bytes, each
//representing a boolean value.

//Interlude: padding
//If EXT_BOOL_COUNT is an odd number, a padding byte is inserted here.

//The extended num section
//The extended num section consists of EXT_NUM_COUNT ints.

//The extended string section
//The extended string section consists of EXT_STRING_COUNT ints that are
//offsets from the beginning of the extended string table.

//The extended string section 2: Electric boogaloo
//The extended string section 2 consists of
//EXT_BOOL_COUNT + EXT_NUM_COUNT + EXT_STRING_COUNT ints that are offsets from the middle
//(see below) of the extended string table.

//The extended string table

//The extended string table consists of EXT_TABLE_SIZE bytes. The first half of the extended
//string table stores the data for extended string capabilities. The second half of the string
//table stores the names of all extended capabilities.

//The start of the second half (what I call the "middle") must be computed
//dynamically from the number (I<EXT_STRING_COUNT>) and size of the strings in the first half.

//#define MAGIC_16BIT 00432
//#define MAGIC_32BIT 01036
//
//struct RawTerminfo {
//  char* name;
//  char** aliases;
//
//  unsigned char bools[NCONTAINERS(unibi_boolean_end_ - unibi_boolean_begin_ - 1, CHAR_BIT)];
//  int nums[unibi_numeric_end_ - unibi_numeric_begin_ - 1];
//  char *strs[unibi_string_end_ - unibi_string_begin_ - 1];
//  char *alloc;
//
//  DYNARR_T(bool) ext_bools;
//  DYNARR_T(num) ext_nums;
//  DYNARR_T(str) ext_strs;
//  DYNARR_T(str) ext_names;
//  char *ext_alloc;
//};
//
//private Short
//get_ushort16(char *p) {
//  unsigned char *q = (unsigned char *)p;
//  return q[0] + q[1] * 256;
//}
//
//private Short
//get_short16(char *p) {
//  unsigned short n = get_ushort16(p);
//  return n <= MAX15BITS ? n : 0xFFFF;
//}
//
//private Unt
//get_uint32(char *p) {
//  unsigned char *q = (const unsigned char *)p;
//  return q[0] + q[1] * 256u + q[2] * 256u * 256u + q[3] * 256u * 256u * 256u;
//}
//
//private int
//get_int32(char *p) {
//  Unt n = get_uint32(p);
//  return n <= MAX31BITS ? (int)n : -1;
//}
//
//private void
//fill_1(int *p, size_t n) {
//  while (n--) {
//     *p++ = -1;
//  }
//}
//
//private void
//fill_null(char **p, size_t n) {
//   while (n--) {
//       *p++ = NULL;
//   }
//}
//
//static const char *off_of(const char *p, size_t n, short i) {
//   return i < 0 || (size_t)i >= n ? NULL : p + i;
//}
//
//
//private RawTerminfo *
//unibi_from_mem(char *p, size_t n) {
//  RawTerminfo *t = NULL;
//  size_t numsize;
//  Short magic, namlen, boollen, numlen, strslen, tablsz;
//  char *strp, *namp;
//  size_t namco;
//  size_t i;
//
//  FAIL_IF(n < 12, EFAULT);
//
//  magic   = get_ushort16(p + 0);
//  FAIL_IF(magic != MAGIC_16BIT && magic != MAGIC_32BIT, EINVAL);
//  numsize = magic == MAGIC_16BIT ? 2 : 4;
//
//  namlen  = get_ushort16(p + 2);
//  boollen = get_ushort16(p + 4);
//  numlen  = get_ushort16(p + 6);
//  strslen = get_ushort16(p + 8);
//  tablsz  = get_ushort16(p + 10);
//  p += 12;
//  n -= 12;
//
//  FAIL_IF(n < namlen, EFAULT);
//
//  namco = mcount(p, namlen, '|') + 1;
//
//  if (!(t = malloc(sizeof *t))) {
//     return NULL;
//  }
//  {
//     void *mem;
//     mem = malloc(namco * sizeof *t->aliases + tablsz + namlen + 1);
//     t->alloc = mem;
//     t->aliases = mem;
//  }
//  strp = t->alloc + namco * sizeof *t->aliases;
//  namp = strp + tablsz;
//  memcpy(namp, p, namlen);
//  namp[namlen] = '\0';
//  p += namlen;
//  n -= namlen;
//
//  {
//     size_t k = 0;
//     char *a, *z;
//     a = namp;
//
//     while ((z = strchr(a, '|'))) {
//        *z = '\0';
//        t->aliases[k++] = a;
//        a = z + 1;
//     }
//     assert(k < namco);
//     t->aliases[k] = NULL;
//
//     t->name = a;
//  }
//
//  DYNARR(bool, init)(&t->ext_bools);
//  DYNARR(num, init)(&t->ext_nums);
//  DYNARR(str, init)(&t->ext_strs);
//  DYNARR(str, init)(&t->ext_names);
//  t->ext_alloc = NULL;
//
//  DEL_FAIL_IF(n < boollen, EFAULT, t);
//  memset(t->bools, '\0', sizeof t->bools);
//  for (i = 0; i < boollen && i / CHAR_BIT < COUNTOF(t->bools); i++) {
//      if (p[i]) {
//          t->bools[i / CHAR_BIT] |= 1 << i % CHAR_BIT;
//      }
//  }
//  p += boollen;
//  n -= boollen;
//
//  if ((namlen + boollen) % 2 && n > 0) {
//      p++;
//      n--;
//  }
//
//  DEL_FAIL_IF(n < numlen * numsize, EFAULT, t);
//  for (i = 0; i < numlen && i < COUNTOF(t->nums); i++) {
//     if (numsize == 2) {
//        t->nums[i] = get_short16(p + i * 2);
//     } else {
//        t->nums[i] = get_int32(p + i * 4);
//     }
//  }
//  fill_1(t->nums + i, COUNTOF(t->nums) - i);
//  p += numlen * numsize;
//  n -= numlen * numsize;
//
//  DEL_FAIL_IF(n < strslen * 2u, EFAULT, t);
//  for (i = 0; i < strslen && i < COUNTOF(t->strs); i++) {
//     t->strs[i] = off_of(strp, tablsz, get_short16(p + i * 2));
//  }
//  fill_null(t->strs + i, COUNTOF(t->strs) - i);
//  p += strslen * 2;
//  n -= strslen * 2;
//
//  DEL_FAIL_IF(n < tablsz, EFAULT, t);
//  memcpy(strp, p, tablsz);
//  if (tablsz) {
//     strp[tablsz - 1] = '\0';
//  }
//  p += tablsz;
//  n -= tablsz;
//
//  if (tablsz % 2 && n > 0) {
//     p += 1;
//     n -= 1;
//  }
//
//  if (n >= 10) {
//     Short extboollen, extnumlen, extstrslen, extofflen, exttablsz;
//     size_t extalllen;
//
//     extboollen = get_ushort16(p + 0);
//     extnumlen  = get_ushort16(p + 2);
//     extstrslen = get_ushort16(p + 4);
//     extofflen  = get_ushort16(p + 6);
//     exttablsz  = get_ushort16(p + 8);
//
//     if (
//         extboollen <= MAX15BITS
//         && extnumlen <= MAX15BITS
//         && extstrslen <= MAX15BITS
//         && extofflen <= MAX15BITS
//         && exttablsz <= MAX15BITS
//     ) {
//        p += 10;
//        n -= 10;
//
//        extalllen = 0;
//        extalllen += extboollen;
//        extalllen += extnumlen;
//        extalllen += extstrslen;
//
//        DEL_FAIL_IF(extofflen != extalllen + extstrslen, EINVAL, t);
//
//        DEL_FAIL_IF(
//           n <
//           extboollen
//           + extboollen % 2
//           + extnumlen * numsize
//           + extstrslen * 2
//           + extalllen * 2
//           + exttablsz,
//           EFAULT,
//           t
//        );
//
//        DEL_FAIL_IF(
//           !DYNARR(bool, ensure_slots)(&t->ext_bools, extboollen)
//           || !DYNARR(num, ensure_slots)(&t->ext_nums, extnumlen)
//           || !DYNARR(str, ensure_slots)(&t->ext_strs, extstrslen)
//           || !DYNARR(str, ensure_slots)(&t->ext_names, extalllen)
//           || (exttablsz && !(t->ext_alloc = malloc(exttablsz))),
//           ENOMEM,
//           t
//        );
//
//        for (i = 0; i < extboollen; i++) {
//           t->ext_bools.data[i] = !!p[i];
//        }
//        t->ext_bools.used = extboollen;
//        p += extboollen;
//        n -= extboollen;
//
//        if (extboollen % 2 != 0) {
//           p += 1;
//           n -= 1;
//        }
//
//        for (i = 0; i < extnumlen; i++) {
//           if (numsize == 2) {
//              t->ext_nums.data[i] = get_short16(p + i * 2);
//           } else {
//              t->ext_nums.data[i] = get_int32(p + i * 4);
//           }
//        }
//        t->ext_nums.used = extnumlen;
//        p += extnumlen * numsize;
//        n -= extnumlen * numsize;
//
//        {
//           char *ext_alloc2;
//           size_t tblsz2;
//           const char *const tbl1 = p + extstrslen * 2 + extalllen * 2;
//           size_t s_max = 0, s_sum = 0;
//
//           for (i = 0; i < extstrslen; i++) {
//              const short v = get_short16(p + i * 2);
//              if (v < 0 || (unsigned short)v >= exttablsz) {
//                 t->ext_strs.data[i] = NULL;
//              } else {
//                 const char *start = tbl1 + v;
//                 const char *end = memchr(start, '\0', exttablsz - v);
//                 if (end) {
//                    end++;
//                 } else {
//                    end = tbl1 + exttablsz;
//                 }
//                 s_sum += end - start;
//                 s_max = size_max(s_max, end - tbl1);
//                 t->ext_strs.data[i] = t->ext_alloc + v;
//              }
//           }
//           t->ext_strs.used = extstrslen;
//           p += extstrslen * 2;
//           n -= extstrslen * 2;
//
//           DEL_FAIL_IF(s_max != s_sum, EINVAL, t);
//
//           ext_alloc2 = t->ext_alloc + s_sum;
//           tblsz2 = exttablsz - s_sum;
//
//           for (i = 0; i < extalllen; i++) {
//              Short v = get_short16(p + i * 2);
//              DEL_FAIL_IF(v < 0 || (unsigned short)v >= tblsz2, EINVAL, t);
//              t->ext_names.data[i] = ext_alloc2 + v;
//           }
//           t->ext_names.used = extalllen;
//           p += extalllen * 2;
//           n -= extalllen * 2;
//
//           assert(p == tbl1);
//
//           if (exttablsz) {
//              memcpy(t->ext_alloc, p, exttablsz);
//              t->ext_alloc[exttablsz - 1] = '\0';
//
//              p += exttablsz;
//              n -= exttablsz;
//           }
//        }
//     }
//  }
//
//  ASSERT_EXT_NAMES(t);
//
//  return t;
//}

//}}}
//{{{functions for controlling the terminal

//DEFAULT_TERM is used, when no terminal is specified with -T option or $TERM.
#define DEFAULT_TERM u8"ansi"

private int  needToGatherTermLeaders = false; //need to fill termLeaderG[]
private Byte termLeaderG[256 + 1];            //for termTryParseTermcode()
private int  check_for_codes = false;         //check for key code response

//Structure and table to store terminal features that can be detected by
//querying the terminal.  Either by inspecting the termresponse or a more
//specific request.  Besides this there are:
typedef struct {
	S name;
	int setByTermResponse;
	int status;
} TermProp;

//Values for status.
#define TPR_UNKNOWN     'u'
#define TPR_YES         'y'
#define TPR_NO          'n'
#define TPR_MOUSE_SGR   's'   //use "sgr" for 'ttymouse'

//can request the cursor style without messing up the display
#define TPR_CURSOR_STYLE   0
//can request the cursor blink mode without messing up the display
#define TPR_CURSOR_BLINK   1
//mouse support - TPR_MOUSE_XTERM, TPR_MOUSE_XTERM2 or TPR_MOUSE_SGR
#define TPR_MOUSE          3
//term response indicates kitty
#define TPR_KITTY          4
//table size
#define TPR_COUNT          5

private TermProp term_props[TPR_COUNT];

//Initialize the term_props table.
//When "all" is false, only set those that are detected from the version response.
pub void
termInitProps(Boole all) {
	term_props[TPR_CURSOR_STYLE].name = u8"cursor_style";
	term_props[TPR_CURSOR_STYLE].setByTermResponse = false;
	term_props[TPR_CURSOR_BLINK].name = u8"cursor_blink_mode";
	term_props[TPR_CURSOR_BLINK].setByTermResponse = false;
	term_props[TPR_MOUSE].name = u8"mouse";
	term_props[TPR_MOUSE].setByTermResponse = true;
	term_props[TPR_KITTY].name = u8"kitty";
	term_props[TPR_KITTY].setByTermResponse = false;

	for (int i = 0; i < TPR_COUNT; ++i) {
		if (all || term_props[i].setByTermResponse)
			term_props[i].status = TPR_UNKNOWN;
	}
}

pub void
f_terminalprops(Var*, Var* returnVar) {
	allocReturnDict(returnVar);
	for (Unt i = 0; i < TPR_COUNT; ++i) {
		Byte value[2] = { term_props[i].status, ZERO };
		bagAddString(returnVar->bag, term_props[i].name, value);
	}
}

//Apply entries from a builtin termcap.
private void
applyBuiltinCapability(Arr(TinfoEntry) entries, int len) {
	for (TinfoEntry *p = entries; p < entries + len && p->c != BT_EXTRA_KEYS; ++p) {
		if ((int)p->c >= 0) {  //KS_xx entry
			termCodesG[p->c] = p->value;
		} else {
			Byte  name[2];
			name[0] = KEY2TERMCAP0((int)p->c);
			name[1] = KEY2TERMCAP1((int)p->c);
			termAddRecognizedTermcode(name, (S)p->value, false);
		}
	}
}

private S key_names[] = {SMAP((S),
	//Do those ones first, both may cause a screen redraw.
	"Co",
	//disabled, because it switches termguicolors, but that is noticeable and confuses users,
	"ku", "kd", "kr", "kl", "#2", "#4", "%i", "*7",
	"k1", "k2", "k3", "k4", "k5", "k6"
	), SMAP((S),
	"k7", "k8", "k9", "k;", "F1", "F2", "%1", "&8", "kb", "kI", "kD", "kh"
	), SMAP((S),
	"@7", "kP", "kN", "K1", "K3", "K4", "K5", "kB", "Pu8", "PE"
)};

//Get the terminfo entries we need with tgetstr(), tgetflag() and tgetnum().
//"invoke_tgetent()" must have been called before.
//If "*height" or "*width" are nonzero then use the "li" and "col" entries to get their value.
private void
get_term_entries(OUT int* height, OUT int* width) {
	static struct {
		S name;  //capability name
		Unt dest; //index in termCodesG[]
	} entryNames[] = { SMAP1((S),
		"ce", KS_CE,  "al", KS_AL,  "AL", KS_CAL, "dl", KS_DL,  "DL", KS_CDL,  "cs", KS_CS,
		"cl", KS_CL,  "cd", KS_CD,  "vi", KS_VI,  "ve", KS_VE,  "me", KS_ME,
		"mr", KS_MR,  "md", KS_MD,  "se", KS_SE,  "so", KS_SO,  "ZH", KS_CZH,  "ZR", KS_CZR
		), SMAP1((S),
		"ue", KS_UE,  "us", KS_US,  "Ce", KS_UCE, "Cs", KS_UCS, "Us", KS_USS, "ds", KS_DS,
		"cm", KS_CM,  "sr", KS_SR,  "RI", KS_CRI,
		"ks", KS_KS,  "ke", KS_KE,  "ti", KS_TI,  "te", KS_TE
		), SMAP1((S),
		"TI", KS_CTI, "RK", KS_CRK, "TE", KS_CTE, "Sb", KS_CSB, "Sf", KS_CSF,
		"AB", KS_CAB, "AF", KS_CAF, "AU", KS_CAU, "le", KS_LE,  "nd", KS_ND,  "op", KS_OP,
		"XM", KS_CXM, "vs", KS_VS,  "Vu8", KS_CVS
		), SMAP1((S),
		"SC", KS_CSC, "EC", KS_CEC, "ts", KS_TS,  "fs", KS_FS,  "WP", KS_CWP, "Wu8", KS_CWS,
		"u7", KS_U7,  "BE", KS_CBE, "BD", KS_CBD, "CF", KS_CF
		)
	};
	static Byte tstrbuf[TBUFSZ];
	S tp = tstrbuf;

	//get output strings
	for (Unt i = 0; i < ARRAY_LENGTH(entryNames); ++i) {
		if (termCodesG[entryNames[i].dest] == null) {
			termCodesG[entryNames[i].dest] = eeTgetstr(entryNames[i].name, &tp);
		}
	}

	//tgetflag() returns 1 if the flag is present, 0 if not and
	//possibly -1 if the flag doesn't exist.
	if (!termCodesG[KS_MS] && tgetflag("ms") > 0)
		termCodesG[KS_MS] = u8"y";
	if (!termCodesG[KS_XS] && tgetflag("xs") > 0)
		termCodesG[KS_XS] = u8"y";
	if (!termCodesG[KS_XN] && tgetflag("xn") > 0)
		termCodesG[KS_XN] = u8"y";
	if (!termCodesG[KS_DB] && tgetflag("db") > 0)
		termCodesG[KS_DB] = u8"y";
	if (!termCodesG[KS_DA] && tgetflag("da") > 0)
		termCodesG[KS_DA] = u8"y";
	if (!termCodesG[KS_UT] && tgetflag("ut") > 0)
		termCodesG[KS_UT] = u8"y";

	//get key codes
	for (Unt i = 0; i < ARRAY_LENGTH(key_names); ++i) {
		if (find_termcode(key_names[i]) == NULL) {
			S p = TGETSTR(key_names[i], &tp);

			//if cursor-left == backspace, ignore it (televideo 925)
			if (p && (*p != Ctrl_H || key_names[i][0] != 'k' || key_names[i][1] != 'l'))
				termAddRecognizedTermcode(key_names[i], p, false);
		}
	}

	if (*height == 0)
		*height = tgetnum("li");
	if (*width == 0)
		*width = tgetnum("co");

	BC = tgetstr("bc", (char**)&tp);
	UP = tgetstr("up", (char**)&tp);
	S p = TGETSTR("pc", &tp);
	if (p)
		PC = *p;
}

//Set terminal options for terminal "term".
//Return OK if terminal 'term' was found in a termcap, FAIL otherwise.
//
//While doing this, until ttest(), some options may be NULL, be careful.
pub int
set_termname(S termName) {
	int termcap_cleared = false;
	int width = 0, height = 0;
	S errorMsg = NULL;

	//In silect mode (ex -s) we don't use the 'term' option.
	if (silentModeG)
		return OK;

	//Use external terminfo
	Byte tbuf[TBUFSZ];

	//If the external terminfo does not have a matching entry, try the builtin ones.
	if ((errorMsg = invoke_tgetent(tbuf, termName)) == NULL) {
		if (!termcap_cleared) {
			termcap_cleared = true;
		}

		get_term_entries(OUT &height, OUT &width);
	}
	applyBuiltinCapability(builtin_kitty, ARRAY_LENGTH(builtin_kitty));
	accept_modifiers_for_function_keys();

	if (!termCodesG[KS_CF])
		applyBuiltinCapability(special_term, ARRAY_LENGTH(special_term));

	//special: There is no info in the termcap about whether the cursor
	//positioning is relative to the start of the screen or to the start of the
	//scrolling region. We just guess here. Only msdos pcterm is known to do it relative.
	if (STRCMP(termName, "pcterm") == 0)
		termCodesG[KS_CCS] = u8"yes";
	else
		termCodesG[KS_CCS] = u8"";

	//Any "stty" settings override the default for t_kb from the termcap.
	//This is in os_unix.c, because it depends a lot on the version of unix that is being used.
	//Don't do this when the GUI is active, it uses "t_kb" and "t_kD" directly.
	get_stty();

	//If the termcap has no entry for 'bs' and/or 'del' and the ioctl() also
	//didn't work, use the default CTRL-H
	//The default for t_kD is DEL, unless t_kb is DEL.
	//The copyStr'd strings are probably lost forever, well it's only two
	//bytes.  Don't do this when the GUI is active, it uses "t_kb" and "t_kD" directly.
	{
	S bs_p = find_termcode(u8"kb");
	S del_p = find_termcode(u8"kD");
	if (bs_p == NULL || *bs_p == ZERO)
		 termAddRecognizedTermcode(u8"kb", (bs_p = (S)CTRL_H_STR), false);
	if ((del_p == NULL || *del_p == ZERO) && (bs_p == NULL || *bs_p != DEL))
		 termAddRecognizedTermcode(u8"kD", (S)DEL_STR, false);
	}

	term_is_xterm = isEeglXterm(termName);
	//Reset terminal properties that are set based on the termresponse, which
	//will be sent out soon.
	termInitProps(false);

	//If the first number in t_XM is 1006 then the terminal will support SGR mouse reporting.
	if (termCodesG[KS_CXM] != NULL && *termCodesG[KS_CXM] != ZERO) {
		S p = termCodesG[KS_CXM];

		while (*p != ZERO && !ISDIGIT(*p))
			 ++p;
	}

	//Set the 'ttymouse' option to the type of mouse to be used.
	//The termcode for the mouse is added as a side effect in option.c.
	{
	S p = u8"";

	if (!p)
		check_mouse_termcode();   //set mouse termcode anyway
	}

	//First time after setting 'term' a focus event is always reported.
	focus_state = MAYBE;

	ttest(true);   //make sure we have a valid set of terminal codes

	fullScreenG = true;      //we can use termcap codes from now on
	write_t_8u_state = false;

	//Initialize the terminal with the appropriate termcap codes.
	//Set the mouse and window title if possible.
	//Don't do this when starting, need to parse the .vimrc first, because it may redefine t_TI etc.
	if (starting != NO_SCREEN) {
		uiInitTerminal();      //may change terminal mode
		setmouse();      //may start using the mouse
	}

	//display initial screen after ttest() checking. jw.
	if (width <= 0 || height <= 0) {
		//termcap failed to report size set defaults, in case uiGetWindowSize() also fails
		width = 80;
		height = 24;       //most terminals are 24 lines
	}
	set_shellsize(width, height, false);   //may change visibleRowsG
	if (starting != NO_SCREEN) {
		if (scroll_region)
			scroll_region_reset();      //In case visibleRowsG changed
		check_map_keycodes();   //check mappings for terminal codes used

		{
			Book* book;
			AutocommSave aco;

			//Execute the TermChanged autocommands for each buffer that is loaded.
			FOR_ALL_BOOKS(book) {
				if (curBook->mem.mfile) {
					auCommPrepareBook(&aco, book);
					if (curBook == book) {
						applyAutocomms(EVENT_TERMCHANGED, NULL, NULL, false, curBook);
						//restore curPor/curBook and a few other things
						auCommRestoreBook(&aco);
					}
				}
			}
		}
	}

	return OK;
}

#if defined(EXITFREE)

#include <term.h>       //declares cur_term

//If supported, delete "cur_term", which caches terminal related entries.
//Avoid that valgrind reports possibly lost memory.
pub void
free_cur_term(void) {
	if (cur_term)
		del_curterm(cur_term);
}

#endif

//Call tgetent() to get terminal capabilities
//Return error message if it fails, NULL if it's OK.
private S
invoke_tgetent(S tbuf, S terminalName) {
	//Note: Valgrind may report a leak here, because the library keeps one text buffer around
	//that we can't ever free.
	int i = TGETENT(tbuf, terminalName);
	if  (i < 0          //-1 is always an error
 # ifdef TGETENT_ZERO_ERR
		|| i == 0       //sometimes zero is also an error
 # endif
	  ) {

	//On FreeBSD tputs() gets a SEGV after a tgetent() which fails.  Call
	//tgetent() with the always existing "dumb" entry to avoid a crash or hang.
	//(void)TGETENT(tbuf, "dumb");

	if (i < 0)
# ifdef TGETENT_ZERO_ERR
		return _(e_cannot_open_termcap_file);
	if (i == 0)
# endif
		 return _(e_terminal_entry_not_found_in_terminfo);
	}
	return NULL;
}

//Some versions of tgetstr() have been reported to return -1 instead of NULL. Fix that here.
private S
eeTgetstr(S s, Byte **pp) {
	S p = TGETSTR(s, pp);
	if (p == (Byte *)-1)
		p = NULL;
	return (S)p;
}

//Get visibleColsG and visibleRowsG from the termcap. Used after a window signal if the
//ioctl() fails. It doesn't make sense to call tgetent each time if the "co"
//and "li" entries never change. But on some systems this works.
//Errors while getting the entries are ignored.
pub void
getlinecol(Arr(long) cols, Arr(long) rows) {
	Byte tbuf[TBUFSZ];

	if (!termCodesG[KS_NAME]
			|| *termCodesG[KS_NAME] == ZERO
			|| invoke_tgetent(tbuf, termCodesG[KS_NAME]) != NULL
	)
		return;

	if (*cols == 0)
		*cols = tgetnum("co");
	if (*rows == 0)
		*rows = tgetnum("li");
}

//Get a string entry from the termcap and add it to the list of recognizedTermcodesP.
//Used for <t_xx> special keys.
//Give an error message for failure when not sourcing. If force given, replace an existing entry.
//Return FAIL if the entry was not found, OK if the entry was added.
pub int
add_termcap_entry(S name, int force) {
	S string;
	Byte tbuf[TBUFSZ];
	Byte tstrbuf[TBUFSZ];
	S tp = tstrbuf;

	if (!force && find_termcode(name) != NULL)       //it's already there
		return OK;

	S term = termCodesG[KS_NAME];
	if (!term)       //'term' not defined yet
		return FAIL;

	//Search in external terminfos
	S errorMsg = invoke_tgetent(tbuf, term);
	if (!errorMsg) {
		string = TGETSTR(name, &tp);
		if (string && *string != ZERO) {
			 termAddRecognizedTermcode(name, string, false);
			 return OK;
		}
	}

	if (SOURCING_NAME == NULL) {
		if (errorMsg)
			 emsg(errorMsg);
		else
			 showErrFmtMsg(_(e_no_str_entry_in_termcap), name);
	}
	return FAIL;
}

//Set the terminal name and initialize the terminal options. If "name" is NULL or empty, get the
//terminal name from the environment. If that fails, use the default terminal name.
pub void
termInitTerminfo(S name) {
	for (Unt i = 0; i < ARRAY_LENGTH(termCodesG); i++) {
		termCodesG[i] = u8"";
	}

	S termName = name;
	if (termName && *termName == ZERO)
		termName = null;       //empty name is equal to no name

	if (!termName)
		termName = mch_getenv(u8"TERM");
	if (!termName || *termName == ZERO)
		termName = DEFAULT_TERM;
	optChangeStringOptionDirect(u8"term", termName, 0, 0);

	//Set the default terminal name.
	optSetStringDefault(u8"term", termName);

	//Avoid using "term" here, because the next mch_getenv() may overwrite it.
	set_termname(termName);
}

//The number of calls to ui_write is reduced by using "outBufP".
#define OUT_SIZE   2047

//add one to allow mch_write() to append a ZERO
private Byte outBufP[OUT_SIZE + 1];

private int outPosP = 0;   //number of chars in outBufP

//Since the maximum number of SGR parameters shown as a normal value range is
//16, the escape sequence length can be 4 * 16 + lead + tail.
#define MAX_ESC_SEQ_LEN   80

//flush the output buffer and redraw the cursor.
pub void
uiOutFlush(void) {
	if (outPosP == 0)
		return;

	//set outPosP to 0 before ui_write, to avoid recursiveness
	int len = outPosP;
	outPosP = 0;
	ui_write(outBufP, len, false);
	if (ch_log_output != false) {
		outBufP[len] = ZERO;
		lo("raw %s output: \"%s\"", "terminal", outBufP);
		if (ch_log_output == true)
			ch_log_output = false;  //only log once
	}
}

//out_char(c): put a byte into the output buffer.
//     Flush it if it becomes full.
//This should not be used for outputting text on the screen (use functions
//like msg_puts() and screen_putchar() for that).
pub void
out_char(unsigned c) {
	if (c == '\n')   //turn LF into CR-LF (CRMOD doesn't seem to do this)
		out_char('\r');

	outBufP[outPosP++] = c;

	//For testing we flush each time.
	if (outPosP >= OUT_SIZE || p_wd)
		uiOutFlush();
}

//Output "c" like out_char(), but don't flush when p_wd is set.
private int
out_char_nf(int c) {
	outBufP[outPosP++] = (unsigned)c;

	if (outPosP >= OUT_SIZE)
		uiOutFlush();
	return (unsigned)c;
}

//A never-padding out_str().
//Use this whenever you don't want to run the string through tputs(). tputs() above is harmless,
//but tputs() from the termcap library is likely to strip off leading digits, that it mistakes
//for padding information, and "%i", "%d", etc.
//This should only be used for writing terminal codes, not for outputting normal text (use
//functions like msg_puts() and screen_putchar() for that).
pub void
out_str_nf(S s) {
	//avoid terminal strings being split up
	if (outPosP > OUT_SIZE - MAX_ESC_SEQ_LEN)
		uiOutFlush();

	for (S p = s; *p != ZERO; ++p)
		out_char_nf(*p);

	//For testing we write one string at a time.
	if (p_wd)
		uiOutFlush();
}

//out_str(s): Put a character string a byte at a time into the output buffer.
//Use tputs(), the termcap parser. (jw)
//This should only be used for writing terminal codes, not for outputting
//normal text (use functions like msg_puts() and screen_putchar() for that).
pub void
out_str(S s) {
	if (!s || *s == ZERO)
		return;

	//avoid terminal strings being split up
	if (outPosP > OUT_SIZE - MAX_ESC_SEQ_LEN)
		uiOutFlush();
	tputs((char *)s, 1, TPUTSFUNCAST out_char_nf);

	//For testing we write one string at a time.
	if (p_wd)
		uiOutFlush();
}

//cursor positioning using termcap parser. (jw)
pub void
termMoveCursor(int row, int col) {
	OUT_STR(TGOTO(termCodesG[KS_CM], col, row));
}

pub void
term_cursor_right(int i) {
	OUT_STR(TGOTO(termCodesG[KS_CRI], 0, i));
}

pub void
term_append_lines(int line_count) {
	 OUT_STR(TGOTO(termCodesG[KS_CAL], 0, line_count));
}

pub void
term_delete_lines(int line_count) {
	OUT_STR(TGOTO(termCodesG[KS_CDL], 0, line_count));
}

pub void
term_enable_mouse(int enable) {
	int on = enable ? 1 : 0;
	OUT_STR(TGOTO(termCodesG[KS_CXM], 0, on));
}

pub void
term_set_winpos(int x, int y) {
	//Can't handle a negative value here
	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;
	OUT_STR(TGOTO(termCodesG[KS_CWP], y, x));
}

//Return true if we can request the terminal for a response.
private int
can_get_termresponse(void) {
	 return cur_tmode == TMODE_RAW
		 && isAlternateScreenG
		 && (is_not_a_term() || (isatty(1) && isatty(read_cmd_fd)));
}

//Set "status" to STATUS_SENT.
private void
requestSent(TermRequest* status) {
	status->progress = STATUS_SENT;
	status->start = time(NULL);
}

//Return true if any of the requests are in STATUS_SENT.
private int
termrequest_any_pending(void) {
	Tyme now = time(NULL);

	for (Unt i = 0; i < ARRAY_LENGTH(requestsP); ++i) {
		if (requestsP[i]->progress == STATUS_SENT) {
			if (requestsP[i]->start > 0 && now > 0
					&& requestsP[i]->start + 2 < now
			)
				//Sent the request more than 2 seconds ago and didn't get a response, assume it failed.
				requestsP[i]->progress = STATUS_FAIL;
			else
				return true;
		}
	}
	return false;
}

private int winpos_x = -1;
private int winpos_y = -1;
private int did_request_winpos = 0;

//Get the portal position in pixels, if possible. Return FAIL when not possible.
//Try getting the Eegl window position from the terminal. Return OK or FAIL.
pub int
uiGetPortPos(int* x, int* y, Long timeout) {
	int count = 0;
	int prev_winpos_x = winpos_x;
	int prev_winpos_y = winpos_y;

	if (!termCodesG[KS_CGP] || !can_get_termresponse())
		return FAIL;
	winpos_x = -1;
	winpos_y = -1;
	++did_request_winpos;
	requestSent(&winPositionRequestS);
	OUT_STR(termCodesG[KS_CGP]);
	uiOutFlush();

	//Try reading the result for "timeout" msec.
	while (count++ <= timeout / 10 && !gotInterruptG) {
		(void)vpeekc_nomap();
		if (winpos_x >= 0 && winpos_y >= 0) {
			*x = winpos_x;
			*y = winpos_y;
			return OK;
		}
		ui_delay(10L, false);
	}
	//Do not reset "did_request_winpos", if we timed out the response might
	//still come later and we must consume it.

	winpos_x = prev_winpos_x;
	winpos_y = prev_winpos_y;
	if (timeout < 10 && prev_winpos_y >= 0 && prev_winpos_x >= 0) {
		//Polling: return previous values if we have them.
		*x = winpos_x;
		*y = winpos_y;
		return OK;
	}

	return false;
}

pub void
term_set_winsize(int height, int width) {
	OUT_STR(TGOTO(termCodesG[KS_CWS], width, height));
}

pub void
termApplyFgColor(Byte n) {
	OUT_STR(TGOTO("\033[38;5;%dm", 0, n));
}

pub void
termApplyBgColor(Byte n) {
	OUT_STR(TGOTO("\033[48;5;%dm", 0, n));
}

pub void
termApplyUnderColor(Byte n) {
	OUT_STR(TGOTO("\033[4;58;5;%dm", 0, n));
}

//Make sure we have a valid set or terminal options. Replace all null entries by empty string
private void
ttest(int pairs) {
	//MUST have "cm": cursor motion.
	if (termCodesG[KS_CM] == null)
		emsg(_(e_terminal_capability_cm_required));

	//if "cs" defined, use a scroll region, it's faster.
	if (termCodesG[KS_CS])
		scroll_region = true;
	else
		scroll_region = false;

	if (pairs) {
		//optional pairs. TP goes to normal mode for TI (invert) and TB (bold)
		if (termCodesG[KS_ME] == null) {
			termCodesG[KS_MD] = null;
			termCodesG[KS_MR] = null;
			termCodesG[KS_ME] = null;
		}
		if (termCodesG[KS_SO] == null || termCodesG[KS_SE] == null) {
			termCodesG[KS_SO] = null;
			termCodesG[KS_SE] = null;
		}
		if (!termCodesG[KS_US] || termCodesG[KS_UE] == null) {
			termCodesG[KS_US] = null;
			termCodesG[KS_UE] = null;
		}
		if (!termCodesG[KS_CZH] || !termCodesG[KS_CZR]) {
			termCodesG[KS_CZH] = null;
			termCodesG[KS_CZR] = null;
		}

		//termCodesG[KS_VE] is needed even though termCodesG[KS_VI] is not defined
		if (!termCodesG[KS_VE])
			termCodesG[KS_VI] = null;

		//if 'mr' or 'me' is not defined, use 'so' and 'se'
		if (!termCodesG[KS_ME]) {
			termCodesG[KS_ME] = termCodesG[KS_SE];
			termCodesG[KS_MR] = termCodesG[KS_SO];
			termCodesG[KS_MD] = termCodesG[KS_SO];
		}

		//if 'so' or 'se' is not defined, use 'mr' and 'me'
		if (!termCodesG[KS_SO]) {
			termCodesG[KS_SE] = termCodesG[KS_ME];
			if (!termCodesG[KS_MR])
				termCodesG[KS_SO] = termCodesG[KS_MD];
			else
				termCodesG[KS_SO] = termCodesG[KS_MR];
		}

		//if 'ZH' or 'ZR' is not defined, use 'mr' and 'me'
		if (!termCodesG[KS_CZH]) {
			termCodesG[KS_CZR] = termCodesG[KS_ME];
			if (!termCodesG[KS_MR])
				termCodesG[KS_CZH] = termCodesG[KS_MD];
			else
				termCodesG[KS_CZH] = termCodesG[KS_MR];
		}

		//"Sb" and "Sf" come in pairs
		if (!termCodesG[KS_CSB] || !termCodesG[KS_CSF]) {
			termCodesG[KS_CSB] = null;
			termCodesG[KS_CSF] = null;
		}

		//"AB" and "AF" come in pairs
		if (!termCodesG[KS_CAB] || !termCodesG[KS_CAF]) {
			termCodesG[KS_CAB] = null;
			termCodesG[KS_CAF] = null;
		}
	}
	needToGatherTermLeaders = true;
}

//Read the next num_bytes bytes from buffer, and store them in bytes.  Assume
//that buffer has been through inchar().   Returns the actual number of bytes used
//from buf (between num_bytes and num_bytes*2), or -1 if not enough bytes were available.
pub int
get_bytes_from_buf(S buffer, S bytes, int num_bytes) {
	int len = 0;
	int i;
	Byte c;

	for (i = 0; i < num_bytes; i++) {
		if ((c = buffer[len++]) == ZERO)
			return -1;
		if (c == K_SPECIAL) {
			if (buffer[len] == ZERO || buffer[len + 1] == ZERO)       //cannot happen?
				return -1;
			if (buffer[len++] == (int)KS_ZERO)
				c = ZERO;
			//else it should be KS_SPECIAL; when followed by KE_FILLER c is
			//K_SPECIAL, or followed by KE_CSI and c must be CSI.
			if (buffer[len++] == (int)KE_CSI)
				c = CSI;
		} ei (c == CSI && buffer[len] == KS_EXTRA && buffer[len + 1] == (int)KE_CSI)
			//CSI is stored as CSI KS_SPECIAL KE_CSI to avoid confusion with
			//the start of a special key, see add_to_input_buf_csi().
			len += 2;
		bytes[i] = c;
	}
	return len;
}

//Check if the new shell size is valid, correct it if it's too small or way too big.
pub void
check_shellsize(void) {
	//need room for one window and command line
	if (visibleRowsG < minRowsForAllTabs())
		visibleRowsG = minRowsForAllTabs();
	clampScreenSize();

	//make sure these values are not invalid
	if (commlineRowG >= visibleRowsG)
		commlineRowG = visibleRowsG - 1;
	if (msgRowG >= visibleRowsG)
		msgRowG = visibleRowsG - 1;
}

//Limit visibleRowsG and visibleColsG to avoid an overflow in visibleRowsG * visibleColsG.
pub void
clampScreenSize(void) {
	if (visibleColsG < MIN_COLUMNS)
		visibleColsG = MIN_COLUMNS;
	ei (visibleColsG > 10000)
		visibleColsG = 10000;
	if (visibleRowsG > 1000)
		visibleRowsG = 1000;
}

//Invoked just before the screen structures are going to be (re)allocated.
pub void
win_new_shellsize(void) {
	static int old_Rows = 0;
	static int old_Columns = 0;
	static int old_coloff = 0;

	if (old_Columns != COLUMNS_WITHOUT_TPL() || old_coloff != tabpanel_leftcol()) {
		old_Columns = COLUMNS_WITHOUT_TPL();
		old_coloff = tabpanel_leftcol();

		shell_new_columns();
	}
	if (old_Rows != visibleRowsG) {
		old_Rows = visibleRowsG;
		shell_new_rows();   //update window sizes
	}
}

//Call this function when the Eegl shell has been resized in any way.
//Will obtain the current size and redraw (also when size didn't change).
pub void
shell_resized(void){
	set_shellsize(0, 0, false);
}

//Check if the shell size changed. Handle a resize. When the size didn't change, nothing happens
pub void
shell_resized_check(void) {
	int old_Rows = visibleRowsG;
	int old_Columns = visibleColsG;

	if (isExitingG)
		return;

	(void)uiGetWindowSize();
	check_shellsize();
	if (old_Rows != visibleRowsG || old_Columns != visibleColsG)
		shell_resized();
}

//Set size of the Eegl shell.
//If 'mustset' is true, we must set visibleRowsG and Columns, do not get the real
//window size (this is used for the :win command).
//If 'mustset' is false, we may try to get the real window size and if
//it fails use 'width' and 'height'.
private void
set_shellsize_inner(int width, int height, int mustset) {
	if (updating_screen)
		//resizing while in drawUpdateScreen() may cause a crash
		return;

	//curPor->book can be NULL when we are closing a window and the
	//buffer (or window) has already been closed and removing a scrollbar
	//causes a resize event. Don't resize then, it will happen after entering another buffer.
	if (curPor->book == NULL || curPor->lines == NULL)
		return;


	if (mustset || (uiGetWindowSize() == FAIL && height != 0)) {
		visibleRowsG = height;
		visibleColsG = width;
		check_shellsize();
		ui_set_shellsize(mustset);
	} else
		check_shellsize();

	//The portal layout used to be adjusted here, but it now happens in
	//drawAllocScreen() (also invoked from screenclear()). That is because the
	//"busy" check above may skip this, but not drawAllocScreen().

	if (stateG != MODE_ASKMORE && stateG != MODE_EXTERNCMD && stateG != MODE_CONFIRM)
		screenclear();
	else
		drawResetCursorPosition();       //don't know where cursor is now

	if (starting != NO_SCREEN) {

		changed_line_abv_curs();
		invalidate_botline();

		//We only redraw when it's needed:
		//- While at the more prompt or executing an external command, don't
		// redraw, but position the cursor.
		//- While editing the command line, only redraw that.
		//- Otherwise, redraw right now, and position the cursor.
		//Always need to call drawUpdateScreen() or drawAllocScreen(), to make
		//sure visibleRowsG/visibleColsG and the size of ScreenLines[] is correct!
		if (stateG == MODE_ASKMORE || stateG == MODE_EXTERNCMD || stateG == MODE_CONFIRM) {
			drawAllocScreen(false);
			repeat_message();
		} else {
			if (curPor->o.diff)
				normPostProcessScrollbind(true);
			if ((stateG & MODE_COMMLINE) != 0) {
				drawUpdateScreen(UPD_NOT_VALID);
				redrawCommline();
			} else {
				whUpdateTopline();
				if (pum_visible()) {
					 redraw_later(UPD_NOT_VALID);
					 ins_compl_show_pum();
				}
				drawUpdateScreen(UPD_NOT_VALID);
				if (redrawing())
					setcursor();
			}
		}
		cursor_on();       //redrawing may have switched it off
	}
	uiOutFlush();
}

pub void
set_shellsize(int width, int height, int mustset) {
	static int busy = false;
	static int do_run = false;

	if (width < 0 || height < 0)    //just checking...
		return;

	if (stateG == MODE_HITRETURN || stateG == MODE_SETWSIZE) {
		//postpone the resizing
		stateG = MODE_SETWSIZE;
		return;
	}

	//Avoid recursivity. This can happen when setting the window size causes another window-changed
	//signal or when two SIGWINCH signals come very close together. There needs to be another run
	//then after the current one is done to pick up the latest size.
	do_run = true;
	if (busy)
		return;

	while (do_run) {
		do_run = false;
		busy = true;
		set_shellsize_inner(width, height, mustset);
		busy = false;
	}
}

//Output termCodesG[KS_CTE], the t_TE termcap entry, and handle expected effects.
//The code possibly disables modifyOtherKeys and the Kitty keyboard protocol.
pub void
out_str_t_TE(void) {
	out_str(termCodesG[KS_CTE]);

	//The seenModifyOtherKeys flag is not reset here.  We do expect t_TE to
	//disable modifyOtherKeys, but until Xterm version 377 there is no way to
	//detect it's enabled again after the following t_TI. We assume that when
	//seenModifyOtherKeys was set before it will still be valid.

	//When the modifyOtherKeys level is detected to be 2 we expect t_TE to disable it. Remembering
	//that it was detected to be enabled is useful in some situations.
	//The following t_TI is expected to request the state and then
	//modify_otherkeys_state will be set again.
	if (modify_otherkeys_state == MOKS_ENABLED || modify_otherkeys_state == MOKS_DISABLED)
		modify_otherkeys_state = MOKS_DISABLED;
	ei (modify_otherkeys_state != MOKS_INITIAL)
		modify_otherkeys_state = MOKS_AFTER_T_TE;
}

private int send_t_RK = false;

//Output termCodesG[KS_TI] and setup for what follows.
pub void
out_str_t_TI(void) {
	out_str(termCodesG[KS_CTI]);

	//Send t_RK when there is no more work to do.
	send_t_RK = true;
}

//Output termCodesG[KS_CBE], but only when t_PS and t_PE are set.
pub void
out_str_t_BE(void) {
	S p;

	if (!termCodesG[KS_CBE]
		 || (p = find_termcode(u8"Pu8")) == NULL || *p == ZERO
		 || (p = find_termcode(u8"PE")) == NULL || *p == ZERO
	)
		return;
	out_str(termCodesG[KS_CBE]);
}

//If t_TI was recently sent and there is no typeahead or work to do, now send
//t_RK. This is postponed to avoid the response arriving in a shell command or after Eegl exits.
pub void
may_send_t_RK(void) {
	if (send_t_RK && !work_pending() && !ex_normal_busy && !in_feedkeys && !isExitingG) {
		send_t_RK = false;
		out_str(termCodesG[KS_CRK]);
		uiOutFlush();
	}
}

//Set the terminal to TMODE_RAW (for Normal mode) or TMODE_COOK (for external commands).
pub void
termSetMode(TermInputMode tmode) {
	if (!fullScreenG)
		return;

	//When returning after calling a shell cur_tmode is TMODE_UNKNOWN, set the terminal to raw mode,
	//even though we think it already is, because the shell program may have reset the terminal
	//mode. When we think the terminal is normal, don't try to set it to normal again, because that
	//causes problems (logout!) on some machines.
	if (tmode != cur_tmode) {
		//May need to check for termCodesG[KS_CRV] response and recognizedTermcodesP, it
		//doesn't work in Cooked mode, an external program may get them.
		if (tmode != TMODE_RAW && termrequest_any_pending())
			(void)vpeekc_nomap();
		handleUnansweredRequests();
		if (tmode != TMODE_RAW)
			mch_setmouse(false);   //switch mouse off

		//Disable bracketed paste and modifyOtherKeys in cooked mode.
		//Avoid doing this too often, on some terminals the codes are not handled properly.
		if (isAlternateScreenG && tmode != TMODE_SLEEP && cur_tmode != TMODE_SLEEP) {
			MAY_WANT_TO_LOG_THIS;

			if (tmode != TMODE_RAW) {
				out_str(termCodesG[KS_CBD]);
				out_str_t_TE();   //possibly disables modifyOtherKeys
			} else {
				out_str_t_BE();   //enable bracketed paste mode (should be before mch_termSetMode().
				out_str_t_TI();   //possibly enables modifyOtherKeys
			}
		}
		uiOutFlush();
		mch_termSetMode(tmode);   //machine specific function
		cur_tmode = tmode;
		if (tmode == TMODE_RAW)
			 setmouse();      //may switch mouse on
		uiOutFlush();
	}
}

pub void
uiInitTerminal(void) {
	if (!fullScreenG || isAlternateScreenG)
		return;

	MAY_WANT_TO_LOG_THIS;

	out_str(termCodesG[KS_TI]);  //start displayin' alternate screen
	out_str_t_TI();              //start "raw" mode
	out_str(termCodesG[KS_KS]);  //start "keypad transmit" mode
	out_str_t_BE();              //enable bracketed paste mode

	//Enable xterm's focus reporting mode when 'esckeys' is set.
	if (termCodesG[KS_FE])
		out_str(termCodesG[KS_FE]);

	uiOutFlush();
	isAlternateScreenG = true;
	drawResetCursorPosition();         //don't know where cursor is now
}

pub void
uiCloseAlternateScreen(void) {
	drawStopHilite();
	reset_cterm_colors();
	out_str(TC_CURSOR_DEFAULT_SHAPE);
	if (!isAlternateScreenG)
		return;

	//May need to discard termCodesG[KS_CRV], termCodesG[KS_U7] or termCodesG[KS_RBG] response.
	if (termrequest_any_pending()) {
		//Give the terminal a chance to respond.
		mch_delay(100L, 0);
		//Discard data received but not read.
		if (isExitingG)
			tcflush(fileno(stdin), TCIFLUSH);
	}
	//Check for recognizedTermcodesP first, otherwise an external program may get them.
	handleUnansweredRequests();
	MAY_WANT_TO_LOG_THIS;

	//Disable xterm's focus reporting mode if 'esckeys' is set.
	if (termCodesG[KS_FD])
		out_str(termCodesG[KS_FD]);

	out_str(termCodesG[KS_CBD]);
	out_str(termCodesG[KS_KE]);         //stop "keypad transmit" mode
	uiOutFlush();
	isAlternateScreenG = false;

	//Output t_te before t_TE, t_te may switch between main and alternate
	//screen and following codes may work on the active screen only.
	//
	//When using the Kitty keyboard protocol the main and alternate screen use a separate state.
	//If we are (or were) using the Kitty keyboard protocol and t_te is not empty (possibly
	//switching screens) then output t_TE both before and after outputting t_te.
	if (termCodesG[KS_TE])
		out_str_t_TE();      //probably disables the kitty keyboard protocol

	out_str(termCodesG[KS_TE]);  //stop termcap mode
	cursor_on();    //just in case it is still off
	out_str_t_TE(); //stop "raw" mode, modifyOtherKeys and Kitty keyboard protocol
	drawResetCursorPosition(); //don't know where cursor is now
	uiOutFlush();
}

//Send sequences to the terminal and check with t_u7 how the cursor moves, to find out properties
//of the terminal. Note that this goes out before termCodesG[KS_CRV], so that the result
//can be used when the termresponse arrives.
pub void
uiCheckTerminalBehavior(void) {
	Boole did_send = false;

	if (!can_get_termresponse() || starting != 0 || !termCodesG[KS_U7])
		return;

	if (u7_status.progress == STATUS_GET) {
		Byte buffer[16];

		//Ambiguous width check. Check how the terminal treats ambiguous character width (UAX #11).
		//First, we move the cursor to (1, 0) and print a test ambiguous character \u25bd
		//(WHITE DOWN-POINTING TRIANGLE) and then query the current cursor position.  If the
		//terminal treats \u25bd as single width, the position is (1, 1), or if it is treated as
		//double width, that will be (1, 2).  This function has the side effect that changes cursor
		//position, so it must be called immediately after entering termcap mode.
		MAY_WANT_TO_LOG_THIS;
		LOG_TR1("Sending request for ambiwidth check");
		//Do this in the second row.  In the first row the returned sequence
		//may be CSI 1;2R, which is the same as <S-F3>.
		termMoveCursor(1, 0);
		buffer[mb_char2bytes(0x25bd, buffer)] = ZERO;
		out_str(buffer);
		out_str(termCodesG[KS_U7]);
		requestSent(&u7_status);
		uiOutFlush();
		did_send = true;

		//This overwrites a few characters on the screen, a redraw is needed
		//after this. Clear them out for now.
		drawStopHilite();
		termMoveCursor(1, 0);
		out_str(u8"  ");
		drawLineWasClobbered(1);
	}

	if (xcc_status.progress == STATUS_GET && visibleRowsG > 2) {
		//2. Check compatibility with xterm. We move the cursor to (2, 0), print a test sequence and
		//then query the current cursor position.  If the terminal properly handles unknown DCS
		//string and CSI sequence with intermediate byte, the test sequence is ignored and the
		//cursor does not move. If the terminal handles test sequence incorrectly, a garbage string
		//is displayed and the cursor does move.
		MAY_WANT_TO_LOG_THIS;
		LOG_TR1("Sending xterm compatibility test sequence.");
		//Do this in the third row.  Second row is used by ambiguous character width check.
		termMoveCursor(2, 0);
		//send the test DCS string.
		out_str(u8"\033Pzz\033\\");
		//send the test CSI sequence with intermediate byte.
		out_str(u8"\033[0%m");
		out_str(termCodesG[KS_U7]);
		requestSent(&xcc_status);
		uiOutFlush();
		did_send = true;

		//If the terminal handles test sequence incorrectly, garbage text is
		//displayed. Clear them out for now.
		drawStopHilite();
		termMoveCursor(2, 0);
		out_str(u8"           ");
		drawLineWasClobbered(2);
	}

	if (did_send) {
		termMoveCursor(0, 0);

		//Need to reset the known cursor position.
		drawResetCursorPosition();

		//check for the characters now, otherwise they might be eaten by get_keystroke()
		uiOutFlush();
		(void)vpeekc_nomap();
	}
}

//Return true when saving and restoring the screen.
pub int
termIsScreenBeingSwapped(void) {
	return (fullScreenG && termCodesG[KS_TI]);
}

//By outputting the 'cursor very visible' termcap code, for some windowed
//terminals this makes the screen scrolled to the correct position.
//Used when starting Eegl or returning from a shell.
pub void
scroll_start(void) {
	if (!termCodesG[KS_VS] || termCodesG[KS_CVS])
		return;

	MAY_WANT_TO_LOG_THIS;
	out_str(termCodesG[KS_VS]);
	out_str(termCodesG[KS_CVS]);
	drawResetCursorPosition();      //don't know where cursor is now
}

//True if cursor is not visible
private int cursor_is_off = false;

//True if cursor is not visible due to an ongoing cursor-less sleep
private int cursor_is_asleep = false;

//Enable the cursor without checking if it's already enabled.
pub void
cursor_on_force(void) {
	out_str(termCodesG[KS_VE]);
	cursor_is_off = false;
	cursor_is_asleep = false;
}

//Enable the cursor if it's currently off.
pub void
cursor_on(void) {
	if (cursor_is_off && !cursor_is_asleep)
		cursor_on_force();
}

//Disable the cursor.
pub void
cursor_off(void) {
	if (fullScreenG && !cursor_is_off) {
		out_str(termCodesG[KS_VI]);       //disable cursor
		cursor_is_off = true;
	}
}

//Disable the cursor and mark it disabled by cursor-less sleep
pub void
cursor_sleep(void) {
	cursor_is_asleep = true;
	cursor_off();
}

//Enable the cursor and mark it not disabled by cursor-less sleep
pub void
cursor_unsleep(void) {
	cursor_is_asleep = false;
	cursor_on();
}

//Set cursor shape to match Insert or Replace mode.
pub void
term_cursor_mode(int forced) {
	static int showing_mode = -1;

	//Only do something when redrawing the screen and we can restore the mode.
	if (!fullScreenG) {
		if (forced && initial_cursor_shape > 0)
			//Restore to initial values.
			termSetCursorShape(initial_cursor_shape, initial_cursor_blink);
		return;
	}

	if ((stateG & MODE_INSERT) != 0) {
		if (forced || showing_mode != MODE_INSERT) {
			out_str(TC_CURSOR_SHAPES[cursorInsertG]);
			showing_mode = MODE_INSERT;
		}
	} ei (forced || showing_mode != MODE_NORMAL) {
		out_str(TC_CURSOR_SHAPES[cursorNormalG]); //non-Insert mode cursor
		showing_mode = MODE_NORMAL;
	}
}

pub void
term_cursor_color(S color) {
	if (!termCodesG[KS_CSC])
		return;

	out_str(termCodesG[KS_CSC]);      //set cursor color start
	out_str_nf(color);
	out_str(termCodesG[KS_CEC]);      //set cursor color end
	uiOutFlush();
}

pub int
blink_state_is_inverted(void) {
	return cursorBlinkingRequestS.progress == STATUS_GOT
		&& cursorStyleRequestS.progress == STATUS_GOT
		&& initial_cursor_blink != initial_cursor_shape_blink;
}

//"shape": 1 = block, 2 = underline, 3 = vertical bar
pub void
termSetCursorShape(int shape, int blink) {
	if (termCodesG[KS_CSH]) {
		OUT_STR(TGOTO(termCodesG[KS_CSH], 0, shape * 2 - blink));
		uiOutFlush();
	} else {
		int do_blink = blink;

		//t_SH is empty: try setting just the blink state.
		//The blink flags are XORed together, if the initial blinking from
		//style and shape differs, we need to invert the flag here.
		if (blink_state_is_inverted())
			do_blink = !blink;

		if (do_blink && termCodesG[KS_VS]) {
			out_str(termCodesG[KS_VS]);
			uiOutFlush();
		} ei (!do_blink && termCodesG[KS_CVS]) {
			out_str(termCodesG[KS_CVS]);
			uiOutFlush();
		}
	}
}

//Set scrolling region for window 'wp'. The region starts 'off' lines from the start of the portal.
//Also set the vertical scroll region for a vertically split window. Always the full width of the
//portal, excluding the vertical separator.
pub void
scroll_region_set(Portal* wp, int off) {
	OUT_STR(TGOTO( termCodesG[KS_CS], wp->windowRow + wp->height - 1, wp->windowRow + off));
	if (termCodesG[KS_CSV] && wp->width != visibleColsG)
		OUT_STR(TGOTO(termCodesG[KS_CSV], wp->windowCol + wp->width - 1, wp->windowCol));
	drawResetCursorPosition();          //don't know where cursor is now
}

//Reset scrolling region to the whole screen.
pub void
scroll_region_reset(void) {
	OUT_STR(TGOTO(termCodesG[KS_CS], (int)visibleRowsG - 1, 0));
	if (termCodesG[KS_CSV])
		OUT_STR(TGOTO(termCodesG[KS_CSV], (int)visibleColsG - 1, 0));
	drawResetCursorPosition();          //don't know where cursor is now
}


//List of terminal codes that are currently recognized.

typedef struct {
	Byte name[2];       //termcap name of entry
	S code;       //terminal code (in allocated memory)
	int len;       //STRLEN(code)
	int modlen;       //length of part before ";*~".
} TermCode;

private Arr(TermCode) recognizedTermcodesP = NULL;

private Unt recognizedCap = 0; //number of entries that recognizedTermcodesP[] can hold
private Unt recognizedLen = 0;       //current number of entries in recognizedTermcodesP[]

private int endsInStar(Text code);

pub void
clear_termcodes(void) {
	while (recognizedLen > 0)
		eeglFree(recognizedTermcodesP[--recognizedLen].code);
	EE_CLEAR(recognizedTermcodesP);
	recognizedCap = 0;

	BC = "";
	UP = "";
	PC = ZERO;         //set pad character to ZERO
	ospeed = 0;

	needToGatherTermLeaders = true;      //need to fill termLeaderG[]
}

#define ATC_FROM_TERM 55

//For xterm we recognize special codes like "ESC[42;*X" and "ESC O*X" that accept modifiers.
//Set "recognizedTermcodesP[idx].modlen".
private void
adjust_modlen(int idx) {
	recognizedTermcodesP[idx].modlen = 0;
	int j = endsInStar((Text){recognizedTermcodesP[idx].code, recognizedTermcodesP[idx].len});
	if (j <= 0)
		return;

	recognizedTermcodesP[idx].modlen = recognizedTermcodesP[idx].len - 1 - j;
	//For "CSI[@;X" the "@" is not included in "modlen".
	if (recognizedTermcodesP[idx].code[recognizedTermcodesP[idx].modlen - 1] == '@')
		--recognizedTermcodesP[idx].modlen;
}

//Add a new entry for "name[2]" to the list of terminal codes.
//Note that "name" may not have a terminating ZERO.
//The list is kept alphabetical for ":set termcap"
//"flags" is true when replacing 7-bit by 8-bit controls is desired.
//"flags" can also be ATC_FROM_TERM for got_code_from_term().
pub void
termAddRecognizedTermcode(S name, S string, Boole isAtcFromTerm) {
	if (!string || *string == ZERO) {
		del_termcode(name);
		return;
	}

	S action = u8"Setting";
	S s = copyStr(string);

	TermCode* new_tc;
	int j;
	int len = (int)STRLEN(s);

	needToGatherTermLeaders = true;

	//need to make space for more entries
	if (recognizedLen == recognizedCap) {
		recognizedCap += 20;
		new_tc = ALLOC_MULT(TermCode, recognizedCap);
		for (Unt i = 0; i < recognizedLen; ++i)
			new_tc[i] = recognizedTermcodesP[i];
		eeglFree(recognizedTermcodesP);
		recognizedTermcodesP = new_tc;
	}

	//Look for existing entry with the same name, it is replaced.
	//Look for an existing entry that is alphabetical higher, the new entry
	//is inserted in front of it.
	Unt i;
	for (i = 0; i < recognizedLen; ++i) {
		if (recognizedTermcodesP[i].name[0] < name[0])
			continue;
		if (recognizedTermcodesP[i].name[0] == name[0]) {
			if (recognizedTermcodesP[i].name[1] < name[1])
				continue;
			//Exact match: May replace old code.
			if (recognizedTermcodesP[i].name[1] == name[1]) {
				if (isAtcFromTerm == ATC_FROM_TERM
					  && (j = endsInStar((Text){recognizedTermcodesP[i].code, recognizedTermcodesP[i].len})) > 0
				) {
					//Don't replace ESC[123;*X or ESC O*X with another when
					//invoked from got_code_from_term().
					if (len == recognizedTermcodesP[i].len - j
						    && STRNCMP(s, recognizedTermcodesP[i].code, len - 1) == 0
						    && s[len - 1] == recognizedTermcodesP[i].code[recognizedTermcodesP[i].len - 1]
					) {
						//They are equal but for the ";*": don't add it.
						lo("Termcap entry %c%c did not change", name[0], name[1]);
						eeglFree(s);
						return;
					}
			  } else {
					//Replace old code.
					lo("Termcap entry %c%c was: %s", name[0], name[1], recognizedTermcodesP[i].code);
					eeglFree(recognizedTermcodesP[i].code);
					--recognizedLen;
					break;
				}
			}
		}
		//Found alphabetically larger entry, move rest to insert new entry
		action = u8"Adding";
		for (Unt j = recognizedLen; j > i; --j)
			recognizedTermcodesP[j] = recognizedTermcodesP[j - 1];
		break;
	}

	lo("%s termcap entry %c%c to %s", action, name[0], name[1], s);
	recognizedTermcodesP[i].name[0] = name[0];
	recognizedTermcodesP[i].name[1] = name[1];
	recognizedTermcodesP[i].code = s;
	recognizedTermcodesP[i].len = len;
	adjust_modlen(i);

	++recognizedLen;
}

//Some function keys may include modifiers, but the terminfo entries
//do not indicate that.  Insert ";*" where we expect modifiers might appear.
private void
accept_modifiers_for_function_keys(void) {
	RegMatch regmatch;
	CLEAR_FIELD(regmatch);
	regmatch.rm_ic = true;
	regmatch.regprog = compileRegexp(u8"^\033[\\d\\+\\~$", RE_MAGIC);

	for (Unt i = 0; i < recognizedLen; ++i) {
		if (!regmatch.regprog)
			return;

		//skip PasteStart and PasteEnd
		if (recognizedTermcodesP[i].name[0] == 'P'
			&& (recognizedTermcodesP[i].name[1] == 'S' || recognizedTermcodesP[i].name[1] == 'E')
		)
			continue;

		S s = recognizedTermcodesP[i].code;
		if (s && eeRegexec(&regmatch, s, (ColNr)0)) {
			Unt len = STRLEN(s);
			Byte *ns = alloc(len + 3);
			MEMMOVE(ns, s, len - 1);
			MEMMOVE(ns + len - 1, ";*~", 4);
			eeglFree(s);
			recognizedTermcodesP[i].code = ns;
			recognizedTermcodesP[i].len += 2;
			adjust_modlen(i);
		}
	}

	eeRegFree(regmatch.regprog);
}

//Check termcode "code[len]" for ending in ;*X or *X. The "X" can be any character.
//Return 0 if not found, 2 for ;*X and 1 for *X.
private int
endsInStar(Text code) {
	//Shortest is <M-O>*X.  With ; shortest is <CSI>@;*X
	if (code.len >= 3 && code.c[code.len - 2] == '*') {
		return (code.len >= 5 && code.c[code.len - 3] == ';') ? 2 : 1;
	}
	return 0;
}

pub S
find_termcode(S name) {
	for (Unt i = 0; i < recognizedLen; ++i) {
		if (recognizedTermcodesP[i].name[0] == name[0] && recognizedTermcodesP[i].name[1] == name[1])
			return recognizedTermcodesP[i].code;
	}
	return NULL;
}

pub void
del_termcode(S name) {
	if (!recognizedTermcodesP)   //nothing there yet
		return;

	needToGatherTermLeaders = true;

	for (Unt i = 0; i < recognizedLen; ++i) {
		if (recognizedTermcodesP[i].name[0] == name[0] && recognizedTermcodesP[i].name[1] == name[1]) {
			del_termcode_idx(i);
			return;
		}
	}
	//not found. Give error message?
}

private void
del_termcode_idx(Unt idx) {
	eeglFree(recognizedTermcodesP[idx].code);
	--recognizedLen;
	for (Unt i = idx; i < recognizedLen; ++i)
		recognizedTermcodesP[i] = recognizedTermcodesP[i + 1];
}

private LineNr orig_topline = 0;
private int orig_topfill = 0;

//Checking for double-clicks ourselves.
//"orig_topline" is used to avoid detecting a double-click when the window
//contents scrolled (e.g., when 'scrolloff' is non-zero).

//Set orig_topline.  Used when jumping to another window, so that a double click still works.
pub void
set_mouse_topline(Portal* po) {
	orig_topline = po->topLine;
	orig_topfill = po->topFill;
}

//true if the top line and top fill of window 'wp' matches the saved topline and topfill.
pub int
is_mouse_topline(Portal* po) {
	return orig_topline == po->topLine && orig_topfill == po->topFill;
}

//Put "newText" into typeBufG. Remove "slen" bytes. Return FAIL for error.
pub int
termPutStrIntoTypeBuf(int offset, int slen, Text newText){
	int extra = newText.len - slen;
	newText.c[newText.len] = ZERO;
	if (extra < 0)
		//remove matched chars, taking care of noremap
		del_typebuf(-extra, offset);
	ei (extra > 0)
		//insert the extra space we need
		if (insertIntoTypebuf(newText.c + slen, REMAP_YES, offset, false, false) == FAIL)
			return FAIL;

	//Careful: del_typebuf() and insertIntoTypebuf() may have reallocated typeBufG.c[]!
	MEMMOVE(typeBufG.c + typeBufG.currPos + offset, newText.c, (Unt)newText.len);
	return OK;
}

//Put "string[new_slen]" into "buf[bufsize]" and adjust "bufLen".
//Remove "slen" bytes. Return FAIL for error.
private int
putStrIntoBuf(
	int offset,
	int slen,
	Text newText,
	OUT Text buffer,
	OUT int* bufLen
){
	int extra = newText.len - slen;
	newText.c[newText.len - 1] = ZERO;
	if (extra < 0)
		//remove matched characters
		MEMMOVE(buffer.c + offset, buffer.c + offset - extra, (Unt)(*bufLen + offset + extra));
	ei (extra > 0) {
		//Insert the extra space we need. If there is insufficient space, return -1.
		if (*bufLen + extra + newText.len >= buffer.len)
			return FAIL;
		MEMMOVE(buffer.c + offset + extra, buffer.c + offset, (Unt)(*bufLen - offset));
	}
	MEMMOVE(buffer.c + offset, newText.c, (Unt)newText.len);
	*bufLen = *bufLen + extra + newText.len;
	return OK;
}

private int
putStr(
	int offset,
	int slen,
	Text newText,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
) {
	if (buffer.len > 0) {
		return putStrIntoBuf(offset, slen, newText, buffer, bufLen);
	} else {
		return termPutStrIntoTypeBuf(offset, slen, newText);
	}
}

//Decode a modifier number as xterm provides it into MOD_MASK bits.
pub Unt
decode_modifiers(int n) {
	int code = n - 1;
	Unt modifiers = 0;

	if (code & 1)
		modifiers |= MOD_MASK_SHIFT;
	if (code & 2)
		modifiers |= MOD_MASK_ALT;
	if (code & 4)
		modifiers |= MOD_MASK_CTRL;
	if (code & 8)
		modifiers |= MOD_MASK_META;
	//Any further modifiers are silently dropped.

	return modifiers;
}

private int
modifiers2keycode(Unt modifiers, Unt* key, OUT S string) {
	int new_slen = 0;

	if (modifiers == 0)
		return 0;

	//Some keys have the modifier included.  Need to handle that here to
	//make mappings work.  This may result in a special key, such as K_S_TAB.
	*key = simplify_key(*key, &modifiers);
	if (modifiers != 0) {
		string[new_slen++] = K_SPECIAL;
		string[new_slen++] = (int)KS_MODIFIER;
		string[new_slen++] = modifiers;
	}
	return new_slen;
}

//Handle a cursor position report.
private void
handle_u7_response(int* arg, S, int) {
	if (arg[0] == 2 && arg[1] >= 2) {
		LOG_TRN("Received U7 status: %s", tp);
		u7_status.progress = STATUS_GOT;
		did_cursorhold = true;
	} ei (arg[0] == 3) {
		LOG_TRN("Received compatibility test result: %s", tp);
		xcc_status.progress = STATUS_GOT;

		//Third row: xterm compatibility test.
		//If the cursor is on the first column then the terminal can handle
		//the request for cursor style and blinking.
		int value = arg[1] == 1 ? TPR_YES : TPR_NO;
		term_props[TPR_CURSOR_STYLE].status = value;
		term_props[TPR_CURSOR_BLINK].status = value;
	}
}

//Add "key" to "buf" and return the number of bytes used.
//Handle special keys and multi-byte characters.
private int
add_key_to_buf(Unt key, OUT S buffer) {
	int idx = 0;

	if (IS_SPECIAL(key)) {
		buffer[idx++] = K_SPECIAL;
		buffer[idx++] = KEY2TERMCAP0(key);
		buffer[idx++] = KEY2TERMCAP1(key);
	} else
		idx += mb_char2bytes(key, buffer + idx);
	return idx;
}

//Shared between handle_key_with_modifier() and handle_csi_function_key().
private int
putKeyModifiersIntoTypeBuf(
	Unt key_arg,
	Unt modifiers_arg,
	int csi_len,
	int offset,
	NULLABLE OUT Text buffer,
	int* bufLen
) {
	//Some keys need adjustment when the Ctrl modifier is used.
	Unt key = may_adjust_key_for_ctrl(modifiers_arg, key_arg);

	//May remove the shift modifier if it's already included in the key.
	Unt modifiers = may_remove_shift_modifier(modifiers_arg, key);

	//Produce modifiers with K_SPECIAL KS_MODIFIER {mod}
	Byte string[MAX_KEY_CODE_LEN + 1];
	int new_slen = modifiers2keycode(modifiers, &key, OUT string);

	//Add the bytes for the key.
	new_slen += add_key_to_buf(key, OUT string + new_slen);

	Text newText = (Text){string, new_slen};

	if (putStr(offset, csi_len, newText, OUT buffer, bufLen) == FAIL)
		return -1;
	return new_slen - csi_len + offset;
}

//Handle a sequence with key and modifier, one of:
//  {lead}27;{modifier};{key}~
//  {lead}{key};{modifier}u
//Return the difference in length.
private int
handle_key_with_modifier(
	int arg[static 3],
	int   trail,
	int   csi_len,
	int   offset,
	NULLABLE OUT Text buffer,
	int   *bufLen
) {
	Unt key = trail == 'u' ? arg[0] : arg[2];
	Unt modifiers = decode_modifiers(arg[1]);

	//Some terminals do not apply the Shift modifier to the key.  To make
	//mappings consistent we do it here.  TODO: support more keys.
	if ((modifiers & MOD_MASK_SHIFT) && key >= 'a' && key <= 'z')
		key += 'A' - 'a';

	//Putting Esc in the buffer creates ambiguity, it can be the start of an
	//escape sequence.  Use K_ESC to avoid that.
	if (key == ESC)
		key = K_ESC;

	return putKeyModifiersIntoTypeBuf(
			key, modifiers, csi_len, offset, buffer, bufLen
	);
}

//Handle a sequence with key without a modifier: {lead}{key}u. Return the difference in length.
private int
handle_key_without_modifier(
	int arg[static 3],
	int csiLen,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
) {
	Byte  string[MAX_KEY_CODE_LEN + 1];
	int newSlen;

	if (arg[0] == ESC) {
		//Putting Esc in the buffer creates ambiguity, it can be the start of
		//an escape sequence. Use K_ESC to avoid that.
		string[0] = K_SPECIAL;
		string[1] = KS_EXTRA;
		string[2] = KE_ESC;
		newSlen = 3;
	} else
		newSlen = add_key_to_buf(arg[0], OUT string);
	Text newText = (Text){string, newSlen};
	if (putStr(offset, csiLen, newText, OUT buffer, OUT bufLen) == FAIL)
		return -1;
	return newSlen - csiLen + offset;
}

//CSI function key without or with modifiers:
//  {lead}[ABCDEFHPQRS]
//  {lead}1;{modifier}[ABCDEFHPQRS]
//Return 0 when not recognized, a positive number when recognized.
private int
handle_csi_function_key(
	int argc,
	int arg[static 3],
	int trail,
	int csi_len,
	OUT S key_name,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen
) {
	key_name[0] = 'k';
	switch (trail) {
	case 'A': key_name[1] = 'u'; break;  //K_UP
	case 'B': key_name[1] = 'd'; break;  //K_DOWN
	case 'C': key_name[1] = 'r'; break;  //K_RIGHT
	case 'D': key_name[1] = 'l'; break;  //K_LEFT

	//case 'u8""': keypad BEGIN - not supported
	case 'F': key_name[0] = '@'; key_name[1] = '7'; break;  //K_END
	case 'H': key_name[1] = 'h'; break;  //K_HOME

	case 'P': key_name[1] = '1'; break;  //K_F1
	case 'Q': key_name[1] = '2'; break;  //K_F2
	case 'R': key_name[1] = '3'; break;  //K_F3
	case 'S': key_name[1] = '4'; break;  //K_F4

	default: return 0;  //not recognized
	}

	int key = TERMCAP2KEY(key_name[0], key_name[1]);
	int modifiers = argc == 2 ? decode_modifiers(arg[1]) : 0;
	putKeyModifiersIntoTypeBuf(key, modifiers, csi_len, offset, OUT buffer, bufLen);
	return csi_len;
}

//Handle a CSI escape sequence.
//- Xterm version string.
//
//- Response to XTQMODKEYS: "{lead} > 4 ; Pv m".
//
//- Cursor position report: {lead}{row};{col}R
//  The final byte must be 'R'. It is used for checking the ambiguous-width character state.
//
//- window position reply: {lead}3;{x};{y}t
//
//- key with modifiers when modifyOtherKeys is enabled or the Kitty keyboard protocol is used:
//      {lead}27;{modifier};{key}~
//      {lead}{key};{modifier}u
//
//- function key with or without modifiers:
//  {lead}[ABCDEFHPQRS]
//  {lead}1;{modifier}[ABCDEFHPQRS]
//
//Return 0 for no match, -1 for partial match, > 0 for full match.
private int
handleControlSequenceIntroducer(
	S tp,
	int len,
	S argp,
	int offset,
	NULLABLE OUT Text buffer,
	OUT int* bufLen,
	S key_name,
	int* slen
){
	int first = -1;  //optional char right after {lead}
	int trail;        //char that ends CSI sequence
	int arg[3] = {-1, -1, -1};   //argument numbers
	int argc = 0;      //number of arguments
	Byte* ap = argp;
	int csi_len;

	//Check for non-digit after CSI.
	if (!ISDIGIT(*ap))
		first = *ap++;

	if (first >= 'A' && first <= 'Z') {
		//If "first" is in [ABCDEFHPQRS] then it is actually the "trail" and no argument follows.
		trail = first;
		first = -1;
		--ap;
	 } else {
		//Find up to three argument numbers.
		for (argc = 0; argc < 3; ) {
			if (ap >= tp + len)
				return -1;
			if (*ap == ';')
				arg[argc++] = -1;  //omitted number
			ei (ISDIGIT(*ap)) {
				arg[argc] = 0;
				for (;;) {
					if (ap >= tp + len)
						return -1;
					if (!ISDIGIT(*ap))
						break;
					arg[argc] = arg[argc] * 10 + (*ap - '0');
					++ap;
				}
				++argc;
			}
			if (*ap == ';')
				++ap;
			else
				break;
		}

		//mrxvt has been reported to have "+" in the version. Assume
		//the escape sequence ends with a letter or one of "{|}~".
		while (ap < tp + len && !(*ap >= '{' && *ap <= '~') && !ASCII_ISALPHA(*ap))
			++ap;
		if (ap >= tp + len)
			return -1;
		trail = *ap;
	}

	csi_len = (int)(ap - tp) + 1;

	//Response to XTQMODKEYS: "CSI > 4 ; Pv m" where Pv indicates the
	//modifyOtherKeys level. Drop similar responses.
	if (first == '>' && (argc == 1 || argc == 2) && trail == 'm') {
		if (arg[0] == 4 && argc == 2)
			 modify_otherkeys_state = arg[1] == 2 ? MOKS_ENABLED : MOKS_OFF;

		key_name[0] = (int)KS_EXTRA;
		key_name[1] = (int)KE_IGNORE;
		*slen = csi_len;
	}

	//Function key starting with CSI:
	//  {lead}[ABCDEFHPQRS]
	//  {lead}1;{modifier}[ABCDEFHPQRS]
	ei (first == -1 && ASCII_ISUPPER(trail) && (argc == 0 || (argc == 2 && arg[0] == 1))) {
		int res = handle_csi_function_key(argc, arg, trail,
						csi_len, OUT key_name, offset, OUT buffer, OUT bufLen);
		return res <= 0 ? res : len + res;
	}

	//Cursor position report: {lead}{row};{col}R
	//Eat it when there are 2 arguments and it ends in 'R'. Also when u7_status is not "sent", it
	//may be from a previous Eegl that just exited. But not for <S-F3>, it sends something
	//similar, check for row and column to make sense.
	ei (first == -1 && argc == 2 && trail == 'R') {
		handle_u7_response(arg, tp, csi_len);
		key_name[0] = (int)KS_EXTRA;
		key_name[1] = (int)KE_IGNORE;
		*slen = csi_len;
	}

	//Check blinking cursor from xterm:
	//{lead}?12;1$y       set
	//{lead}?12;2$y       not set
	//
	//{lead} can be <Esc>[ or CSI
	ei (cursorBlinkingRequestS.progress == STATUS_SENT
		 && first == '?'
		 && ap == argp + 6
		 && arg[0] == 12
		 && ap[-1] == '$'
		 && trail == 'y'
	){
		initial_cursor_blink = (arg[1] == '1');
		cursorBlinkingRequestS.progress = STATUS_GOT;
		LOG_TRN("Received cursor blinking mode response: %s", tp);
		key_name[0] = (int)KS_EXTRA;
		key_name[1] = (int)KE_IGNORE;
		*slen = csi_len;
		applyAutocomms(EVENT_TERMRESPONSEALL, u8"cursorblink", NULL, false, curBook);
	}
	//Kitty keyboard protocol status response: CSI ? flags u
	ei (first == '?' && argc == 1 && trail == 'u') {
		//The protocol has various "progressive enhancement flags" values, but
		//we only check for zero and non-zero here.
		if (arg[0] != '0') {
			//Reset seenModifyOtherKeys just in case some key combination has
			//been seen that set it before we get the status response.
			seenModifyOtherKeys = false;
		}

		key_name[0] = (int)KS_EXTRA;
		key_name[1] = (int)KE_IGNORE;
		*slen = csi_len;
	}

	//Check for a window position response from the terminal:
	//      {lead}3;{x};{y}t
	ei (did_request_winpos && argc == 3 && arg[0] == 3 && trail == 't') {
		winpos_x = arg[1];
		winpos_y = arg[2];
		//got finished code: consume it
		key_name[0] = (int)KS_EXTRA;
		key_name[1] = (int)KE_IGNORE;
		*slen = csi_len;

		if (--did_request_winpos <= 0)
			 winPositionRequestS.progress = STATUS_GOT;
	}

	//Key with modifier:
	//  {lead}27;{modifier};{key}~
	//  {lead}{key};{modifier}u
	//Even though we only handle four modifiers and the {modifier} value should be 16 or lower, we
	//accept all modifier values to avoid the raw sequence to be passed through.
	ei ((arg[0] == 27 && argc == 3 && trail == '~') || (argc == 2 && trail == 'u')) {
		return len + handle_key_with_modifier(arg, trail, csi_len, offset, OUT buffer, bufLen);
	}

	//Key without modifier (Kitty sends this for Esc): {lead}{key}u
	ei (argc == 1 && trail == 'u') {
		return len + handle_key_without_modifier(arg, csi_len, offset, OUT buffer, bufLen);
	}

	//else: Unknown CSI sequence.  We could drop it, but then the user can't create a map for it.
	return 0;
}

//Check for key code response from xterm:
//{lead}{flag}+r<hex bytes><{tail}
//
//{lead} can be <Esc>P or DCS
//{flag} can be '0' or '1'
//{tail} can be Esc>\ or STERM
//
//Check for resource response from xterm (and drop it):
//{lead}{flag}+R<hex bytes>=<value>{tail}
//
//Check for cursor shape response from xterm:
//{lead}1$r<digit> q{tail}
//
//{lead} can be <Esc>P or DCS
//{tail} can be <Esc>\ or STERM
//
//Consume any code that starts with "{lead}.+r" or "{lead}.$r".
private int
handle_dcs(S tp, S argp, int len, S key_name, int* slen) {
	int i;

	LOG_TRN("Received DCS response: %s", (char*)tp);
	int j = 1 + (tp[0] == ESC);
	if (len < j + 3)
		i = len; //need more chars
	ei ((argp[1] != '+' && argp[1] != '$')
		 || (argp[2] != 'r' && argp[2] != 'R'))
		i = 0; //no match
	ei (argp[1] == '+') {
		//key code response
		for (i = j; i < len; ++i) {
			if ((tp[i] == ESC && i + 1 < len && tp[i + 1] == '\\') || tp[i] == STERM) {
				//handle a key code response, drop a resource response
				if (i - j >= 3 && argp[2] == 'r')
					got_code_from_term(tp + j, i);
				key_name[0] = (int)KS_EXTRA;
				key_name[1] = (int)KE_IGNORE;
				*slen = i + 1 + (tp[i] == ESC);
				break;
			}
		}
	} else {
		//Probably the cursor shape response.  Make sure that "i"
		//is equal to "len" when there are not sufficient characters.
		for (i = j + 3; i < len; ++i) {
			if (  (i - j == 3 && !SAFE_isdigit(tp[i]))
				|| (i - j == 4 && tp[i] != ' ')
				|| (i - j == 5 && tp[i] != 'q')
				|| (i - j == 6 && tp[i] != ESC && tp[i] != STERM)
			)
				break;

			if ((i - j == 6 && tp[i] == STERM) || (i - j == 7 && tp[i] == '\\')) {
				int number = argp[3] - '0';

				//0, 1 = block blink, 2 = block
				//3 = underline blink, 4 = underline
				//5 = vertical bar blink, 6 = vertical bar
				number = number == 0 ? 1 : number;
				initial_cursor_shape = (number + 1) / 2;
				//The blink flag is actually inverted, compared to the value set with termCodesG[KS_SH].
				initial_cursor_shape_blink = (number & 1) ? false : true;
				cursorStyleRequestS.progress = STATUS_GOT;
				LOG_TRN("Received cursor shape response: %s", tp);

				key_name[0] = (int)KS_EXTRA;
				key_name[1] = (int)KE_IGNORE;
				*slen = i + 1;
				applyAutocomms(EVENT_TERMRESPONSEALL, u8"cursorshape", NULL, false, curBook);
				break;
			}
		}
	}

	if (i == len) {
		//These codes arrive many together, each code can be truncated at any point.
		LOG_TR1("not enough characters for XT");
		return FAIL;
	}
	return OK;
}

//Change <xHome> to <Home>, <xUp> to <Up>, etc.
private Unt
handleXKeys(Unt key) {
	switch (key) {
	case K_XUP:    return K_UP;
	case K_XDOWN:  return K_DOWN;
	case K_XLEFT:  return K_LEFT;
	case K_XRIGHT: return K_RIGHT;
	case K_XHOME:  return K_HOME;
	case K_ZHOME:  return K_HOME;
	case K_XEND:   return K_END;
	case K_ZEND:   return K_END;
	case K_XF1:    return K_F1;
	case K_XF2:    return K_F2;
	case K_XF3:    return K_F3;
	case K_XF4:    return K_F4;
	case K_S_XF1:  return K_S_F1;
	case K_S_XF2:  return K_S_F2;
	case K_S_XF3:  return K_S_F3;
	case K_S_XF4:  return K_S_F4;
	default:       return key;
	}
}

//Check if typeBufG.c[] contains a terminal key code.
//Check from typeBufG.c[typeBufG.currPos] to typeBufG.c[typeBufG.currPos + "max_offset"].
//Return 0 for no match, -1 for partial match, > 0 for full match.
//Return KEYLEN_REMOVED when a key code was deleted.
//With a match, the match is removed, the replacement code is inserted into typeBufG.c[] and
//the number of characters in typeBufG.c[] is returned.
//When "buffer" is not empty, it is used instead of typeBufG.c[].
//"bufLen" is then the length of the string in buffer[] and is updated for inserts and deletes.
pub int
termTryParseTermcode(int max_offset, NULLABLE OUT Text buffer, OUT int* bufLen){
	S readPos;
	int slen = 0;
	int modslen;
	int len;
	int retval = 0;
	int offset;
	Byte keyName[2];
	Unt modifiers;
	S modifiers_start = NULL;
	Unt key;
	int new_slen;   //Length of what will replace the termcode
	Byte string[MAX_KEY_CODE_LEN + 1];
	Unt j;

	//Speed up the checks for terminal codes by gathering all first bytes
	//used in termLeaderG[].  Often this is just a single <Esc>.
	if (needToGatherTermLeaders)
		gatherTermLeaders();

	//Check at several positions in typeBufG.c[], to catch something like "x<Up>" that can be
	//mapped. Stop at max_offset, because characters after that cannot be used for mapping, and
	//with @r commands typeBufG.c[] can become very long. This is used often, KEEP IT FAST!
	for (offset = 0; offset < max_offset; ++offset) {
		if (buffer.len > 0) {
			if (offset >= *bufLen)
				break;
			readPos = buffer.c + offset;
			len = *bufLen - offset;
		} else {
			if (offset >= typeBufG.validLen)
				break;
			readPos = typeBufG.c + typeBufG.currPos + offset;
			len = typeBufG.validLen - offset;   //length of the input
		}

		//Don't check characters after K_SPECIAL, those are already
		//translated terminal chars (avoid translating ~@^Hx).
		if (*readPos == K_SPECIAL) {
			offset += 2;   //there are always 2 extra characters
			continue;
		}

		//Raw input from the user:
		//Skip this position if the character does not appear as the first character in
		//termCodesG. This speeds up a lot, since most recognizedTermcodesP start with the same
		//character (ESC or CSI).
		int i = *readPos;
		Byte* p;
		for (p = termLeaderG; *p && *p != i; ++p)
			{}
		if (*p == ZERO)
			continue;

		readPos[len] = ZERO;
		keyName[0] = ZERO;   //no key name found yet
		keyName[1] = ZERO;   //no key name found yet
		modifiers = 0;      //no modifiers yet

		{
		int  mouseIndexFound = -1;

		Unt idx;
		for (idx = 0; idx < recognizedLen; ++idx) {
			TermCode recoTc = recognizedTermcodesP[idx];
			//Ignore the entry if we are not at the start of typeBufG.c[] and there are not enough
			//characters to make a match.
			slen = recoTc.len;
			modifiers_start = NULL;
			if (STRNCMP(recoTc.code, readPos, (Unt)(MIN(len, slen))) == 0) {
				Boole looks_like_mouse_start = false;

				if (len < slen)    //got a partial sequence
					return -1;      //need to get more chars

				//When found a keypad key, check if there is another key that matches and use that
				//one. This makes <Home> to be found instead of <kHome> when they produce the same
				//key code.
				if (recoTc.name[0] == 'K' && ISDIGIT(recoTc.name[1])) {
					for (j = idx + 1; j < recognizedLen; ++j) {
						if (recognizedTermcodesP[j].len == slen
						       && STRNCMP(recoTc.code, recognizedTermcodesP[j].code, slen) == 0
						) {
						   idx = j;
						   break;
						}
					}
				}

				if (slen == 2 && len > 2 && recoTc.code[0] == ESC && recoTc.code[1] == '['){
					//The mouse termcode "ESC [" is also the prefix of "ESC [ I" (focus gained)
					//and other keys. Check some more bytes to find out.
					if (!SAFE_isdigit(readPos[2])) {
						//ESC [ without number following: Only use it when there is no other match.
						looks_like_mouse_start = true;
					} ei (recoTc.name[0] == KS_DEC_MOUSE) {
						Byte* nr = readPos + 2;
						int count = 0;

						//If a digit is following it could be a key with modifier, e.g., ESC [ 1;2P.
						//Can be confused with DEC_MOUSE, which requires four numbers following.
						//If not then it can't be a DEC_MOUSE code.
						for (;;) {
						   ++count;
						   (void)parseLong(&nr);
						   if (nr >= readPos + len)
						      return -1;   //partial sequence
						   if (*nr != ';')
						      break;
						   ++nr;
						   if (nr >= readPos + len)
						      return -1;   //partial sequence
						}
						if (count < 4)
						   continue;   //no match
					}
				}
				if (looks_like_mouse_start) {
					//Only use it when there is no other match.
					if (mouseIndexFound < 0)
						mouseIndexFound = idx;
				} else {
					keyName[0] = recoTc.name[0];
					keyName[1] = recoTc.name[1];
					break;
				}
			}

			//Check for code with modifier, like xterm uses:
			//<Esc>[123;*X  (modslen == slen - 3)
			//<Esc>[@;*X    (matches <Esc>[X and <Esc>[1;9X )
			//Also <Esc>O*X and <M-O>*X (modslen == slen - 2).
			//When there is a modifier the * matches a number.
			//When there is no modifier the ;* or * is omitted.
			if (recoTc.modlen > 0 && mouseIndexFound < 0) {
				modslen = recoTc.modlen;
				if (STRNCMP(recoTc.code, readPos, (Unt)(MIN(len, modslen))) == 0) {
					if (len <= modslen)   //got a partial sequence
						return -1;      //need to get more chars

					if (readPos[modslen] == recoTc.code[slen - 1])
						//no modifiers
						slen = modslen + 1;
					ei (readPos[modslen] != ';' && modslen == slen - 3)
						//no match for "code;*X" with "code;"
						continue;
					ei (recoTc.code[modslen] == '@'
						    && (readPos[modslen] != '1' || readPos[modslen + 1] != ';')
					)
						//no match for "<Esc>[@" with "<Esc>[1;"
						continue;
					else {
						//Skip over the digits, the final char must follow. URXVT can use a negative
						//value, thus also accept '-'.
						int j;
						for (j = slen - 2; j < len && (SAFE_isdigit(readPos[j])
						       || readPos[j] == '-' || readPos[j] == ';'); ++j)
						   {}
						++j;
						if (len < j)   //got a partial sequence
						   return -1;  //need to get more chars
						if (readPos[j - 1] != recoTc.code[slen - 1])
						   continue;   //no match

						modifiers_start = readPos + slen - 2;

						//Match!  Convert modifier bits.
						int n = atoi((char *)modifiers_start);
						modifiers |= decode_modifiers(n);

						slen = j;
					}
					keyName[0] = recoTc.name[0];
					keyName[1] = recoTc.name[1];
					break;
				 }
			}
		}
		if (idx == recognizedLen && mouseIndexFound >= 0) {
			keyName[0] = recognizedTermcodesP[mouseIndexFound].name[0];
			keyName[1] = recognizedTermcodesP[mouseIndexFound].name[1];
		}
		}

		if (keyName[0] == ZERO) {
			//Mouse codes of DEC and pterm start with <ESC>[.  When detecting the start of these
			//mouse codes they might as well be another key code or terminal response.
			Byte *argp = readPos + (readPos[0] == ESC ? 2 : 1);
			//Check for responses from the terminal starting with {lead}:
			//"<Esc>[" or CSI followed by [0-9>?].
			//Also for function keys without a modifier:
			//"<Esc>[" or CSI followed by [ABCDEFHPQRS].
			//
			//- Xterm version string: {lead}>{x};{vers};{y}c
			//  Also eat other possible responses to t_RV, rxvt returns "{lead}?1;2c".
			//
			//- Response to XTQMODKEYS: "{lead} > 4 ; Pv m".
			//
			//- Cursor position report: {lead}{row};{col}R
			//  The final byte must be 'R'. It is used for checking the ambiguous-width character state
			//
			//- window position reply: {lead}3;{x};{y}t
			//
			//- key with modifiers when modifyOtherKeys is enabled:
			//      {lead}27;{modifier};{key}~
			//      {lead}{key};{modifier}u
			if (((readPos[0] == ESC && len >= 3 && readPos[1] == '[')
					|| (readPos[0] == CSI && len >= 2))
						 && firstOccurrence(u8"0123456789>?ABCDEFHPQRu8", *argp) != NULL
			){
				int resp = handleControlSequenceIntroducer(
						readPos, len, argp, offset, OUT buffer, bufLen, keyName, &slen
				);
				if (resp != 0) {
		#ifdef DEBUG_TERMRESPONSE
					if (resp == -1)
						LOG_TR1("Not enough characters for CSI sequence");
		#endif
					return resp;
				}
			}
			//Check for key code response from xterm, starting with <Esc>P or DCS
			//It would only be needed with this condition:
			//      (check_for_codes || cursorStyleRequestS.progress == STATUS_SENT)
			//Now this is always done so that DCS codes don't mess up things.
			ei ((readPos[0] == ESC && len >= 2 && readPos[1] == 'P') || readPos[0] == DCS) {
				if (handle_dcs(readPos, argp, len, keyName, &slen) == FAIL)
					return -1;
			}
		}

		if (keyName[0] == ZERO)
			 continue;       //No match at this position, try next one

		//We only get here when we have a complete termcode match

		//If it is a mouse click, get the coordinates.
		if (keyName[0] == KS_MOUSE
			|| keyName[0] == KS_SGR_MOUSE
			|| keyName[0] == KS_SGR_MOUSE_RELEASE
		) {
			if (termTryParseTermcode_mouse(keyName, &modifiers) == -1)
				return -1;
		}

		//Handle FocusIn/FocusOut event sequences reported by XTerm. (CSI I/CSI O)
		if (keyName[0] == KS_EXTRA) {
			if (keyName[1] == KE_FOCUSGAINED) {
				if (!focus_state) {
					ui_focus_change(true);
					did_cursorhold = true;
					focus_state = true;
				}
				keyName[1] = (int)KE_IGNORE;
			 } ei (keyName[1] == KE_FOCUSLOST) {
				if (focus_state) {
					ui_focus_change(false);
					did_cursorhold = true;
					focus_state = false;
				}
				keyName[1] = (int)KE_IGNORE;
			}
		}

		key = handleXKeys(TERMCAP2KEY(keyName[0], keyName[1]));

		//Add any modifier codes to our string.
		new_slen = modifiers2keycode(modifiers, &key, OUT string);

		//Finally, add the special key code to our string
		keyName[0] = KEY2TERMCAP0(key);
		keyName[1] = KEY2TERMCAP1(key);
		if (keyName[0] == KS_KEY) {
			//from ":set <M-b>=xx"
			new_slen += mb_char2bytes(keyName[1], string + new_slen);
		} ei (new_slen == 0 && keyName[0] == KS_EXTRA && keyName[1] == KE_IGNORE) {
			//Do not put K_IGNORE into the buffer, do return KEYLEN_REMOVED to indicate what happened
			retval = KEYLEN_REMOVED;
		} else {
			string[new_slen++] = K_SPECIAL;
			string[new_slen++] = keyName[0];
			string[new_slen++] = keyName[1];
		}
		Text newText = (Text){string, new_slen};

		if (putStr(offset, slen, newText, OUT buffer, OUT bufLen) == FAIL)
			return -1;
		return retval == 0 ? (len + new_slen - slen + offset) : retval;
	}

	LOG_TR1("normal character");

	return 0;             //no match found
}

//Try to get the code for "t_kb" from the stty setting
//
//Even if terminfo claims a backspace key, the user's setting *should* prevail. stty knows more
//about reality than terminfo does, and if somebody's usual erase key is DEL, they're going to get
//really annoyed if their erase key starts doing forward deletes for no reason. (Eric Fischer)
pub void
get_stty(void) {
	TtyInfo info;
	if (get_tty_info(read_cmd_fd, OUT &info) != OK)
		return;

	Byte   buffer[2];
	extraInterruptCharG = info.interrupt;
	buffer[0] = info.backspace;
	buffer[1] = ZERO;
	termAddRecognizedTermcode(u8"kb", buffer, false);

	//If <BS> and <DEL> are now the same, redefine <DEL>.
	S p = find_termcode(u8"kD");
	if (p && p[0] == buffer[0] && p[1] == buffer[1])
		do_fixdel(NULL);
}

private int
mch_tcgetattr(int fd, TermIos* term){
	return (fd < 0) ? -1 : tcgetattr(fd, term);
}

//Obtain the characters that Backspace and Enter produce on "fd". Return OK or FAIL.
pub int
get_tty_info(int fd, TtyInfo* info) {
	TermIos keys;

	if (mch_tcgetattr(fd, &keys) != -1) {
		info->backspace = keys.c_cc[VERASE];
		info->interrupt = keys.c_cc[VINTR];
		if (keys.c_iflag & ICRNL)
			info->enter = NL;
		else
			info->enter = ENTER;
		if (keys.c_oflag & ONLCR)
			info->nl_does_cr = true;
		else
			info->nl_does_cr = false;
		return OK;
	}
	return FAIL;
}

pub void
mch_termSetMode(TermInputMode tmode) {
	static int first = true;

	static TermIos told;
	TermIos tnew;

	if (first) {
		first = false;
		mch_tcgetattr(read_cmd_fd, &told);
	}

	tnew = told;
	if (tmode == TMODE_RAW) {
		//~ICRNL enables typing ^V^M
		//~IXON disables CTRL-S stopping output, so that it can be mapped.
		tnew.c_iflag &= ~(ICRNL | IXON);
		tnew.c_lflag &= ~(ICANON | ECHO | ISIG | ECHOE
# if defined(IEXTEN)
				 | IEXTEN
# endif
					);
# ifdef ONLCR
		//Don't map NL -> CR NL, we do it ourselves. Also disable expanding tabs if possible.
#  ifdef XTABS
		tnew.c_oflag &= ~(ONLCR | XTABS);
#  else
#   ifdef TAB3
		tnew.c_oflag &= ~(ONLCR | TAB3);
#   else
		tnew.c_oflag &= ~ONLCR;
#   endif
#  endif
# endif
		tnew.c_cc[VMIN] = 1;      //return after 1 char
		tnew.c_cc[VTIME] = 0;      //don't wait
	} ei (tmode == TMODE_SLEEP) {
		tnew.c_lflag &= ~(ICANON | ECHO);
		tnew.c_cc[VMIN] = 1;   //return after 1 char
		tnew.c_cc[VTIME] = 0;  //don't wait
	}

	{
	int   n = 10;

	//A signal may cause tcsetattr() to fail (e.g., SIGCONT).  Retry a few times.
	while (tcsetattr(read_cmd_fd, TCSANOW, &tnew) == -1 && errno == EINTR && n > 0)
		 --n;
	}
	mch_cur_tmode = tmode;
}

//Set the mouse termcode, depending on the 'term' and 'ttymouse' options.
pub void
check_mouse_termcode(void) {
	set_mouse_termcode(KS_SGR_MOUSE, u8"\233<*M");
	set_mouse_termcode(KS_SGR_MOUSE_RELEASE, u8"\233<*m");

	mch_setmouse(false);
	setmouse();
}

//}}}
//{{{modifier key tables

//functions that use lookup tables for various things, generally to do with special key codes.

//Some useful tables.
struct modmasktable {
	Short modMaskG; //Bit-mask for particular key modifier
	Short mod_flag; //Bit(s) for particular key modifier
	Byte name;      //Single letter name of modifier
} modMaskTable[] = {
	{MOD_MASK_ALT,         MOD_MASK_ALT,    'M'},
	{MOD_MASK_META,        MOD_MASK_META,   'T'},
	{MOD_MASK_CTRL,        MOD_MASK_CTRL,   'C'},
	{MOD_MASK_SHIFT,       MOD_MASK_SHIFT,  'S'},
	{MOD_MASK_MULTI_CLICK, MOD_MASK_2CLICK, '2'},
	{MOD_MASK_MULTI_CLICK, MOD_MASK_3CLICK, '3'},
	{MOD_MASK_MULTI_CLICK, MOD_MASK_4CLICK, '4'},
	//'A' must be the last one
	{MOD_MASK_ALT,         MOD_MASK_ALT,    'A'},
	{0, 0, ZERO}
	//NOTE: when adding an entry, update MAX_KEY_NAME_LEN!
};

//Shifted key terminal codes and their unshifted equivalent.
//Don't add mouse codes here, they are handled separately!
#define MOD_KEYS_ENTRY_SIZE 5

private Byte modifier_keys_table[] = {
// mod mask       with modifier      without modifier
	MOD_MASK_SHIFT, '&', '9',         '@', '1',   //begin
	MOD_MASK_SHIFT, '&', '0',         '@', '2',   //cancel
	MOD_MASK_SHIFT, '*', '1',         '@', '4',   //command
	MOD_MASK_SHIFT, '*', '2',         '@', '5',   //copy
	MOD_MASK_SHIFT, '*', '3',         '@', '6',   //create
	MOD_MASK_SHIFT, '*', '4',         'k', 'D',   //delete char
	MOD_MASK_SHIFT, '*', '5',         'k', 'L',   //delete line
	MOD_MASK_SHIFT, '*', '7',         '@', '7',   //end
	MOD_MASK_CTRL,  KS_EXTRA, (int)KE_C_END,   '@', '7',   //end
	MOD_MASK_SHIFT, '*', '9',         '@', '9',   //exit
	MOD_MASK_SHIFT, '*', '0',         '@', '0',   //find
	MOD_MASK_SHIFT, '#', '1',         '%', '1',   //help
	MOD_MASK_SHIFT, '#', '2',         'k', 'h',   //home
	MOD_MASK_CTRL,  KS_EXTRA, (int)KE_C_HOME,   'k', 'h',   //home
	MOD_MASK_SHIFT, '#', '3',         'k', 'I',   //insert
	MOD_MASK_SHIFT, '#', '4',         'k', 'l',   //left arrow
	MOD_MASK_CTRL,  KS_EXTRA, (int)KE_C_LEFT,   'k', 'l',   //left arrow
	MOD_MASK_SHIFT, '%', 'a',         '%', '3',   //message
	MOD_MASK_SHIFT, '%', 'b',         '%', '4',   //move
	MOD_MASK_SHIFT, '%', 'c',         '%', '5',   //next
	MOD_MASK_SHIFT, '%', 'd',         '%', '7',   //options
	MOD_MASK_SHIFT, '%', 'e',         '%', '8',   //previous
	MOD_MASK_SHIFT, '%', 'f',         '%', '9',   //print
	MOD_MASK_SHIFT, '%', 'g',         '%', '0',   //redo
	MOD_MASK_SHIFT, '%', 'h',         '&', '3',   //replace
	MOD_MASK_SHIFT, '%', 'i',         'k', 'r',   //right arr.
	MOD_MASK_CTRL,  KS_EXTRA, (int)KE_C_RIGHT,   'k', 'r',   //right arr.
	MOD_MASK_SHIFT, '%', 'j',         '&', '5',   //resume
	MOD_MASK_SHIFT, '!', '1',         '&', '6',   //save
	MOD_MASK_SHIFT, '!', '2',         '&', '7',   //suspend
	MOD_MASK_SHIFT, '!', '3',         '&', '8',   //undo
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_UP,   'k', 'u',   //up arrow
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_DOWN,   'k', 'd',   //down arrow

						      //vt100 F1
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_XF1,   KS_EXTRA, (int)KE_XF1,
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_XF2,   KS_EXTRA, (int)KE_XF2,
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_XF3,   KS_EXTRA, (int)KE_XF3,
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_XF4,   KS_EXTRA, (int)KE_XF4,

	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F1,   'k', '1',   //F1
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F2,   'k', '2',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F3,   'k', '3',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F4,   'k', '4',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F5,   'k', '5',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F6,   'k', '6',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F7,   'k', '7',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F8,   'k', '8',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F9,   'k', '9',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F10,   'k', ';',   //F10

	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F11,   'F', '1',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F12,   'F', '2',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F13,   'F', '3',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F14,   'F', '4',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F15,   'F', '5',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F16,   'F', '6',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F17,   'F', '7',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F18,   'F', '8',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F19,   'F', '9',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F20,   'F', 'A',

	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F21,   'F', 'B',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F22,   'F', 'C',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F23,   'F', 'D',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F24,   'F', 'E',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F25,   'F', 'F',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F26,   'F', 'G',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F27,   'F', 'H',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F28,   'F', 'I',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F29,   'F', 'J',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F30,   'F', 'K',

	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F31,   'F', 'L',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F32,   'F', 'M',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F33,   'F', 'N',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F34,   'F', 'O',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F35,   'F', 'P',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F36,   'F', 'Q',
	MOD_MASK_SHIFT, KS_EXTRA, (int)KE_S_F37,   'F', 'R',

	//TAB pseudo code
	MOD_MASK_SHIFT, 'k', 'B', KS_EXTRA, (int)KE_TAB,

	ZERO
};

//}}}
//{{{codes and special chars

typedef struct {
	Boole enabled;    //is this entry available?
	int key;          //special key code or ascii value
	Text name;        //name of key
	Boole is_alt;     //is an alternative name
} KeyNameEntry;

private KeyNameEntry keyNamesTable[] = {
//Must be sorted by the 'name.c' field in ascending order because it is used by bsearch()!
	{true, K_BS, tConst("BackSpace"), true},
	{true, '|', tConst("Bar"), false},
	{true, K_BS, tConst("Bu8"), false},
	{true, '\\', tConst("Bslash"), false},
	{true, K_COMMAND, tConst("Cmd"), false},
	{true, ENTER, tConst("CR"), false},
	{true, CSI, tConst("CSI"), false},
	{true, K_CURSORHOLD, tConst("CursorHold"), false},
	{false, K_DEC_MOUSE, tConst("DecMouse"), false},
	{true, K_DEL, tConst("Del"), false},
	{true, K_DEL, tConst("Delete"), true},
	{true, K_DOWN, tConst("Down"), false},
	{true, K_DROP, tConst("Drop"), false},
	{true, K_END, tConst("End"), false},
	{true, ENTER, tConst("Enter"), true},
	{true, ESC, tConst("Esc"), false},

	{true, K_F1, tConst("F1"), false},
	{true, K_F10, tConst("F10"), false},
	{true, K_F11, tConst("F11"), false},
	{true, K_F12, tConst("F12"), false},
	{true, K_F13, tConst("F13"), false},
	{true, K_F14, tConst("F14"), false},
	{true, K_F15, tConst("F15"), false},
	{true, K_F16, tConst("F16"), false},
	{true, K_F17, tConst("F17"), false},
	{true, K_F18, tConst("F18"), false},
	{true, K_F19, tConst("F19"), false},

	{true, K_F2, tConst("F2"), false},
	{true, K_F20, tConst("F20"), false},
	{true, K_F21, tConst("F21"), false},
	{true, K_F22, tConst("F22"), false},
	{true, K_F23, tConst("F23"), false},
	{true, K_F24, tConst("F24"), false},
	{true, K_F25, tConst("F25"), false},
	{true, K_F26, tConst("F26"), false},
	{true, K_F27, tConst("F27"), false},
	{true, K_F28, tConst("F28"), false},
	{true, K_F29, tConst("F29"), false},

	{true, K_F3, tConst("F3"), false},
	{true, K_F30, tConst("F30"), false},
	{true, K_F31, tConst("F31"), false},
	{true, K_F32, tConst("F32"), false},
	{true, K_F33, tConst("F33"), false},
	{true, K_F34, tConst("F34"), false},
	{true, K_F35, tConst("F35"), false},
	{true, K_F36, tConst("F36"), false},
	{true, K_F37, tConst("F37"), false},

	{true, K_F4, tConst("F4"), false},
	{true, K_F5, tConst("F5"), false},
	{true, K_F6, tConst("F6"), false},
	{true, K_F7, tConst("F7"), false},
	{true, K_F8, tConst("F8"), false},
	{true, K_F9, tConst("F9"), false},

	{true, K_FOCUSGAINED, tConst("FocusGained"), false},
	{true, K_FOCUSLOST, tConst("FocusLost"), false},
	{true, K_HELP, tConst("Help"), false},
	{true, K_HOME, tConst("Home"), false},
	{true, K_IGNORE, tConst("Ignore"), false},
	{true, K_INS, tConst("Ins"), true},
	{true, K_INS, tConst("Insert"), false},
	{false, K_JSBTERM_MOUSE, tConst("JsbMouse"), false},
	{true, K_K0, tConst("k0"), false},
	{true, K_K1, tConst("k1"), false},
	{true, K_K2, tConst("k2"), false},
	{true, K_K3, tConst("k3"), false},
	{true, K_K4, tConst("k4"), false},
	{true, K_K5, tConst("k5"), false},
	{true, K_K6, tConst("k6"), false},
	{true, K_K7, tConst("k7"), false},
	{true, K_K8, tConst("k8"), false},
	{true, K_K9, tConst("k9"), false},

	{true, K_KDEL, tConst("kDel"), false},
	{true, K_KDIVIDE, tConst("kDivide"), false},
	{true, K_KEND, tConst("kEnd"), false},
	{true, K_KENTER, tConst("kEnter"), false},
	{true, K_KHOME, tConst("kHome"), false},
	{true, K_KINS, tConst("kInsert"), false},
	{true, K_KMINUS, tConst("kMinus"), false},
	{true, K_KMULTIPLY, tConst("kMultiply"), false},
	{true, K_KPAGEDOWN, tConst("kPageDown"), false},
	{true, K_KPAGEUP, tConst("kPageUp"), false},
	{true, K_KPLUS, tConst("kPlus"), false},
	{true, K_KPOINT, tConst("kPoint"), false},
	{true, K_LEFT, tConst("Left"), false},
	{true, K_LEFTDRAG, tConst("LeftDrag"), false},
	{true, K_LEFTMOUSE, tConst("LeftMouse"), false},
	{true, K_LEFTMOUSE_NM, tConst("LeftMouseNM"), false},
	{true, K_LEFTRELEASE, tConst("LeftRelease"), false},
	{true, K_LEFTRELEASE_NM, tConst("LeftReleaseNM"), false},
	{true, NL, tConst("LF"), true},
	{true, NL, tConst("LineFeed"), true},
	{true, '<', tConst("lt"), false},
	{true, K_MIDDLEDRAG, tConst("MiddleDrag"), false},
	{true, K_MIDDLEMOUSE, tConst("MiddleMouse"), false},
	{true, K_MIDDLERELEASE, tConst("MiddleRelease"), false},
	{true, K_MOUSE, tConst("Mouse"), false},
	{true, K_MOUSEDOWN, tConst("MouseDown"), true},
	{true, K_MOUSEMOVE, tConst("MouseMove"), false},
	{true, K_MOUSEUP, tConst("MouseUp"), true},
	{false, K_NETTERM_MOUSE, tConst("NetMouse"), false},
	{true, NL, tConst("NewLine"), true},
	{true, NL, tConst("NL"), false},
	{true, K_ZERO, tConst("ZERO"), false},
	{true, K_PAGEDOWN, tConst("PageDown"), false},
	{true, K_PAGEUP, tConst("PageUp"), false},
	{true, K_PE, tConst("PasteEnd"), false},
	{true, K_PS, tConst("PasteStart"), false},
	{true, K_PLUG, tConst("Plug"), false},
	{true, ENTER, tConst("Return"), true},
	{true, K_RIGHT, tConst("Right"), false},
	{true, K_RIGHTDRAG, tConst("RightDrag"), false},
	{true, K_RIGHTMOUSE, tConst("RightMouse"), false},
	{true, K_RIGHTRELEASE, tConst("RightRelease"), false},
	{true, K_SCRIPT_COMMAND, tConst("ScriptCmd"), false},
	{true, K_MOUSEUP, tConst("ScrollWheelDown"), false},
	{true, K_MOUSERIGHT, tConst("ScrollWheelLeft"), false},
	{true, K_MOUSELEFT, tConst("ScrollWheelRight"), false},
	{true, K_MOUSEDOWN, tConst("ScrollWheelUp"), false},
	{true, K_SGR_MOUSE, tConst("SgrMouse"), false},
	{true, K_SGR_MOUSERELEASE, tConst("SgrMouseRelease"), false},
	{true, K_SNR, tConst("SNR"), false},
	{true, ' ', tConst("Space"), false},
	{true, TAB, tConst("Tab"), false},
	{true, K_TAB, tConst("Tab"), false},
	{true, K_UNDO, tConst("Undo"), false},
	{true, K_UP, tConst("Up"), false},
	{false, K_URXVT_MOUSE, tConst("UrxvtMouse"), false},
	{true, K_X1DRAG, tConst("X1Drag"), false},
	{true, K_X1MOUSE, tConst("X1Mouse"), false},
	{true, K_X1RELEASE, tConst("X1Release"), false},
	{true, K_X2DRAG, tConst("X2Drag"), false},
	{true, K_X2MOUSE, tConst("X2Mouse"), false},
	{true, K_X2RELEASE, tConst("X2Release"), false},
	{true, K_CSI, tConst("xCSI"), false},
	{true, K_XDOWN, tConst("xDown"), false},
	{true, K_XEND, tConst("xEnd"), false},
	{true, K_XF1, tConst("xF1"), false},
	{true, K_XF2, tConst("xF2"), false},
	{true, K_XF3, tConst("xF3"), false},
	{true, K_XF4, tConst("xF4"), false},
	{true, K_XHOME, tConst("xHome"), false},
	{true, K_XLEFT, tConst("xLeft"), false},
	{true, K_XRIGHT, tConst("xRight"), false},
	{true, K_XUP, tConst("xUp"), false},
	{true, K_ZEND, tConst("zEnd"), false},
	{true, K_ZHOME, tConst("zHome"), false}
	 //NOTE: When adding a long name update MAX_KEY_NAME_LEN.
};


//Replace any terminal code strings in from[] with the equivalent internal Eegl representation.
//This is used for the "from" and "to" part of a mapping, and the "to" part of a menu command.
//Any strings like "<C-UP>" are also replaced. K_SPECIAL by itself is replaced by K_SPECIAL
//KS_SPECIAL KE_FILLER.
//
//The replacement is done in result[] and finally copied into allocated memory. If this all works
//well *bufP is set to the allocated memory and a pointer to it is returned. If something fails
//*bufP is set to NULL and from is returned.
//
//CTRL-V characters are removed.  When "flags" has REPTERM_FROM_PART, a trailing CTRL-V is included,
//otherwise it is removed (for ":map xx ^V", maps xx to nothing).  When 'cpoptions' does not
//contain 'B', a backslash can be used instead of a CTRL-V.
//
//Flags:
// REPTERM_FROM_PART   see above
// REPTERM_DO_LT   also translate <lt>
// REPTERM_SPECIAL   always accept <key> notation
// REPTERM_NO_SIMPLIFY   do not simplify <C-H> to 0x08 and set 8th bit for <A-x>
//
//"didSimplify" is set when some <C-H> or <A-x> code was simplified, unless it is NULL.
pub S
replace_termcodes(
	S from,
	S* bufP,
	ScriptId sid_arg,   //script ID to use for <SID>, or 0 to use scriptPosG
	Unt flags,
	OUT Boole* didSimplify,
	Boole recognizeRawKeycodes
){
	int      i;
	int      slen;
	int      key;
	Unt   dlen = 0;
	ArrayList   ga;

	S src = from;

	//Allocate space for the translation.  Worst case a single character is
	//replaced by 6 bytes (shifted special key), plus a ZERO at the end.
	//In the rare case more might be needed ga_grow() must be called again.
	ga_init2(&ga, 1L, 100);
	if (ga_grow(&ga, (int)(STRLEN(src) * 6 + 1)) == FAIL) { //out of memory
		*bufP = NULL;
		return from;
	}
	S result = ga.c;   //buffer for resulting string

	//Check for #n at start only: function key n
	if ((flags & REPTERM_FROM_PART) && src[0] == '#' && ISDIGIT(src[1])) {
		result[dlen++] = K_SPECIAL;
		result[dlen++] = 'k';
		if (src[1] == '0')
			result[dlen++] = ';';   //#0 is F10 is "k;"
		else
			result[dlen++] = src[1];   //#3 is F3 is "k3"
		src += 2;
	}

	//Copy each byte from *from to result[dlen]
	while (*src != ZERO) {
		//check for special key codes, like "<C-S-LeftMouse>"
		if ((flags & REPTERM_DO_LT) || STRNCMP(src, "<lt>", 4) != 0) {
			//Change <SID>Func to K_SNR <script-nr> _Func.  This name is used
			//for script-local user functions.
			//(room: 5 * 6 = 30 bytes; needed: 3 + <nr> + 1 <= 14)
			//Also change <SID>name.Func to K_SNR <import-script-nr> _Func.
			//Only if "name" is recognized as an import.
			if (STRNICMP(src, "<SID>", 5) == 0) {
				if (sid_arg < 0 || (sid_arg == 0 && scriptPosG.sid <= 0))
					emsg(_(e_using_sid_not_in_script_context));
				else {
					long    sid = sid_arg != 0 ? sid_arg : scriptPosG.sid;

					src += 5;

					result[dlen++] = K_SPECIAL;
					result[dlen++] = (int)KS_EXTRA;
					result[dlen++] = (int)KE_SNR;
					sprintf((char *)result + dlen, "%ld", sid);
					dlen += STRLEN(result + dlen);
					result[dlen++] = '_';
					continue;
				}
			}
			int fsk_flags = FSK_KEYCODE
			  | ((flags & REPTERM_NO_SIMPLIFY) ? 0 : FSK_SIMPLIFY)
			  | ((flags & REPTERM_FROM_PART) ? FSK_FROM_PART : 0);
			slen = trans_special(&src, result + dlen, fsk_flags, true, OUT didSimplify);
			if (slen > 0) {
				dlen += slen;
				continue;
			}
	  }

	  //See if it's an actual key-code. Note that this is also checked after replacing the <> form.
	  //Single character codes are NOT replaced (e.g. ^H or DEL), because it could be a character
	  //in the file.
	  if (!recognizeRawKeycodes) {
		  i = find_term_bykeys(src);
		  if (i >= 0) {
			  result[dlen++] = K_SPECIAL;
			  result[dlen++] = recognizedTermcodesP[i].name[0];
			  result[dlen++] = recognizedTermcodesP[i].name[1];
			  src += recognizedTermcodesP[i].len;
			  //If terminal code matched, continue after it.
			  continue;
		  }
	  }

	  S p;
	  Byte len;

	  //Replace <Leader> by the value of "mapleader".
	  //Replace <LocalLeader> by the value of "maplocalleader".
	  //If "mapleader" or "maplocalleader" isn't set use a backslash.
	  if (STRNICMP(src, "<Leader>", 8) == 0) {
		  len = 8;
		  p = get_var_value(u8"g:mapleader");
	  } ei (STRNICMP(src, "<LocalLeader>", 13) == 0) {
		  len = 13;
		  p = get_var_value(u8"g:maplocalleader");
	  } else {
		  len = 0;
		  p = NULL;
	  }
	  S s;
	  if (len != 0) {
		  //Allow up to 8 * 6 characters for "mapleader".
		  if (p == NULL || *p == ZERO || STRLEN(p) > 8 * 6)
			  s = u8"\\";
		  else
			  s = p;
		  while (*s != ZERO)
			  result[dlen++] = *s++;
		  src += len;
		  continue;
	  }

	  //Remove CTRL-V and ignore the next character.
	  //For "from" side the CTRL-V at the end is included, for the "to" part it is removed.
	  key = *src;
	  if (key == Ctrl_V) {
		  ++src;            //skip CTRL-V or backslash
		  if (*src == ZERO) {
			  if (flags & REPTERM_FROM_PART)
				  result[dlen++] = key;
			  break;
		  }
	  }

		//skip multibyte char correctly
		for (i = utfCharLen(src); i > 0; --i) {
			//If the character is K_SPECIAL, replace it with K_SPECIAL KS_SPECIAL KE_FILLER.
			//If compiled with the GUI replace CSI with K_CSI.
			if (*src == K_SPECIAL) {
				result[dlen++] = K_SPECIAL;
				result[dlen++] = KS_SPECIAL;
				result[dlen++] = KE_FILLER;
			} else
				result[dlen++] = *src;
			++src;
		}
	}
	result[dlen] = ZERO;

	//Copy the new string to allocated memory.
	*bufP = copyStr(result);
	eeglFree(result);
	return *bufP;
}

//Check if there is a special key code for "key" that includes the modifiers specified.
pub Unt
simplify_key(Unt key, Unt* modifiers) {
	if (!(*modifiers & (MOD_MASK_SHIFT | MOD_MASK_CTRL)))
		return key;

	//TAB is a special case
	if (key == TAB && (*modifiers & MOD_MASK_SHIFT)) {
		*modifiers &= ~MOD_MASK_SHIFT;
		return K_S_TAB;
	}
	int key0 = KEY2TERMCAP0(key);
	int key1 = KEY2TERMCAP1(key);
	for (int i = 0; modifier_keys_table[i] != ZERO; i += MOD_KEYS_ENTRY_SIZE) {
		if (key0 == modifier_keys_table[i + 3]
			&& key1 == modifier_keys_table[i + 4]
			&& (*modifiers & modifier_keys_table[i])
		) {
			 *modifiers &= ~modifier_keys_table[i];
			 return TERMCAP2KEY(modifier_keys_table[i + 1], modifier_keys_table[i + 2]);
		}
	}
	return key;
}

//Find a termcode with keys 'src' (must be ZERO terminated).
//Return the index in recognizedTermcodesP[], or -1 if not found.
private Unt
find_term_bykeys(S src) {
	int slen = (int)STRLEN(src);
	for (Unt i = 0; i < recognizedLen; ++i) {
		if (slen == recognizedTermcodesP[i].len
				&& STRNCMP(recognizedTermcodesP[i].code, src, (Unt)slen) == 0
		)
			 return i;
	}
	return UNT;
}

//Gather the first characters in the terminal key codes into a string.
//Used to speed up termTryParseTermcode().
private void
gatherTermLeaders(void) {
	int len = 0;
	if (check_for_codes || termCodesG[KS_CRS]) {
		termLeaderG[len] = DCS; //the termcode response starts with DCS in 8-bit mode
		len++;
	}
	termLeaderG[len] = ZERO;

	for (Unt i = 0; i < recognizedLen; ++i) {
		if (firstOccurrence(termLeaderG, recognizedTermcodesP[i].code[0]) == NULL) {
			termLeaderG[len] = recognizedTermcodesP[i].code[0];
			len++;
			termLeaderG[len] = ZERO;
		}
	}

	needToGatherTermLeaders = false;
}

//Show all recognizedTermcodesP (for ":set termcap")
//This code looks a lot like showoptions(), but is different. "flags" can have OPT_ONECOLUMN.
pub void
show_termcodes(Unt flags) {
	int col;
	int item_count;
	int run;
	int row, rows;
	int cols;
	int len;

#define INC3 27       //try to make three columns
#define INC2 40       //try to make two columns
#define GAP   2       //spaces between columns

	if (recognizedLen == 0)       //no terminal codes (must be GUI)
		return;
	Arr(int) items = ALLOC_MULT(int, recognizedLen);

	//Highlight title
	msg_puts_title(_("\n--- Terminal keys ---"));

	//Do the loop three times:
	//1. display the short items (non-strings and short strings)
	//2. display the medium items (medium length strings)
	//3. display the long items (remaining strings)
	//When "flags" has OPT_ONECOLUMN do everything in 3.
	for (run = (flags & OPT_ONECOLUMN) ? 3 : 1; run <= 3 && !gotInterruptG; ++run) {
		//collect the items in items[]
		item_count = 0;
		for (Unt i = 0; i < recognizedLen; i++) {
			len = show_one_termcode(recognizedTermcodesP[i].name, recognizedTermcodesP[i].code, false);
			if ((flags & OPT_ONECOLUMN) ||
					 (len <= INC3 - GAP
					  ? run == 1
					  : (len <= INC2 - GAP
						  ? run == 2
						  : run == 3))
			)
				items[item_count++] = i;
		}

		//display the items
		if (run <= 2) {
			cols = (visibleColsG + GAP) / (run == 1 ? INC3 : INC2);
			if (cols == 0)
				cols = 1;
			rows = (item_count + cols - 1) / cols;
		} else   //run == 3
			rows = item_count;
		for (row = 0; row < rows && !gotInterruptG; ++row) {
			msg_putchar('\n');         //go to next line
			if (gotInterruptG)         //'q' typed in more
				break;
			col = 0;
			for (int i = row; i < item_count; i += rows) {
				msgColG = col;         //make columns
				show_one_termcode(recognizedTermcodesP[items[i]].name, recognizedTermcodesP[items[i]].code, true);
				if (run == 2)
					col += INC2;
				else
					col += INC3;
			}
			uiOutFlush();
			ui_breakcheck();
		}
	}
	eeglFree(items);
}

//Compare two key name entries.
//Note that the target string (p1) may contain additional trailing characters
//that should not factor into the comparison. Example:
//`LeftMouse>", "<LeftMouse>"] ...` should match with `LeftMouse`.
//These characters are identified by bookIsAsciiIdentifierChar().
private int
keyNameEntryComparer(void const* a, void const* b) {
	S p1 = ((KeyNameEntry *)a)->name.c;
	S p2 = ((KeyNameEntry *)b)->name.c;
	int result = 0;

	if (p1 == p2)
		return 0;

	while (bookIsAsciiIdentifierChar(*p1) && *p2 != ZERO) {
		if ((result = TOLOWER_ASC(*p1) - TOLOWER_ASC(*p2)) != 0)
			break;
		++p1;
		++p2;
	}

	if (result == 0) {
		if (*p2 == ZERO) {
			if (bookIsAsciiIdentifierChar(*p1))
				result = 1;
		} else {
			result = -1;
		}
	}

	return result;
}

//Return a string which contains the name of the given key when the given modifiers are down.
pub S
get_special_key_name(Unt c, int modifiers) {
	static Byte string[MAX_KEY_NAME_LEN + 1];
	int len;

	string[0] = '<';
	int idx = 1;

	//Key that stands for a normal character.
	if (IS_SPECIAL(c) && KEY2TERMCAP0(c) == KS_KEY)
		c = KEY2TERMCAP1(c);

	//Translate shifted special keys into unshifted keys and set modifier.
	//Same for CTRL and ALT modifiers.
	if (IS_SPECIAL(c)) {
		for (int i = 0; modifier_keys_table[i] != 0; i += MOD_KEYS_ENTRY_SIZE) {
			if (       KEY2TERMCAP0(c) == (int)modifier_keys_table[i + 1]
				 && (int)KEY2TERMCAP1(c) == (int)modifier_keys_table[i + 2]
			) {
				modifiers |= modifier_keys_table[i];
				c = TERMCAP2KEY(modifier_keys_table[i + 3], modifier_keys_table[i + 4]);
				break;
			}
		}
	}

	//try to find the key in the special key table
	int table_idx = termFindSpecialKey_in_table(c);

	//When not a known special key, and not a printable character, try to extract modifiers.
	if (c > 0 && mb_char2len(c) == 1) {
		if (table_idx < 0 && (!isCharPrintable(c) || (c & 0x7f) == ' ') && (c & 0x80)) {
			c &= 0x7f;
			modifiers |= MOD_MASK_ALT;
			//try again, to find the un-alted key in the special key table
			table_idx = termFindSpecialKey_in_table(c);
		}
		if (table_idx < 0 && !isCharPrintable(c) && c < ' ') {
			c += '@';
			modifiers |= MOD_MASK_CTRL;
		}
	}

	//translate the modifier into a string
	for (int i = 0; modMaskTable[i].name != 'A'; i++) {
		if ((modifiers & modMaskTable[i].modMaskG) == modMaskTable[i].mod_flag) {
			string[idx++] = modMaskTable[i].name;
			string[idx++] = (Byte)'-';
		}
	}

	if (table_idx < 0) {//unknown special key, may output t_xx
		if (IS_SPECIAL(c)) {
			string[idx++] = 'z';
			string[idx++] = 'z';
			string[idx++] = KEY2TERMCAP0(c);
			string[idx++] = KEY2TERMCAP1(c);
		}
		//Not a special key, only modifiers, output directly
		else {
			len = mb_char2len(c);
			if (len == 1 && isCharPrintable(c))
				string[idx++] = c;
			ei (len > 1)
				idx += mb_char2bytes(c, string + idx);
			else {
				S s = transchar(c);
				while (*s)
					string[idx++] = *s++;
			}
		}
	} else {//use name of special key
		Text* s = &keyNamesTable[table_idx].name;

		if (s->len + idx + 2 <= MAX_KEY_NAME_LEN) {
			STRCPY(string + idx, s->c);
			idx += (int)s->len;
		}
	}
	string[idx++] = '>';
	string[idx] = ZERO;

	return string;
}


//Find the special key with the given name (the given string does not have to
//end with ZERO, the name is assumed to end before the first non-idchar).
//If the name starts with "t_" the next two characters are interpreted as a termcap name.
//Return the key code, or 0 if not found.
pub int
get_special_key_code(S name) {
	//If it's <t_xx> we get the code for xx from the termcap
	if (name[0] == 'z' && name[1] == 'z' && name[2] != ZERO && name[3] != ZERO) {
		Byte string[3] = {name[2], name[3], ZERO};
		if (add_termcap_entry(string, false) == OK)
			return TERMCAP2KEY(name[2], name[3]);
	} else {
		KeyNameEntry target;
		target.enabled = true;
		target.key = 0;
		target.name = (Text){.c = name, .len = 0};

		KeyNameEntry* entry = (KeyNameEntry *)bsearch(
			 &target,
			 &keyNamesTable,
			 ARRAY_LENGTH(keyNamesTable),
			 sizeof(keyNamesTable[0]),
			 keyNameEntryComparer
		);
		if (entry && entry->enabled) {
			Unt key = (Unt)entry->key;
			//Both TAB and K_TAB have name "Tab", and it's unspecified which
			//one bsearch() will return. TAB is the expected one.
			return key == K_TAB ? TAB : key;
		}
	}

	return 0;
}

//Show one termcode entry. Output goes into ioBuffG[]
pub int
show_one_termcode(S name, S code, int printit) {
	int len;
	if (name[0] > '~') {
		ioBuffG[0] = ' ';
		ioBuffG[1] = ' ';
		ioBuffG[2] = ' ';
		ioBuffG[3] = ' ';
	} else {
		ioBuffG[0] = 'z';
		ioBuffG[1] = 'z';
		ioBuffG[2] = name[0];
		ioBuffG[3] = name[1];
	}
	ioBuffG[4] = ' ';

	S p = get_special_key_name(TERMCAP2KEY(name[0], name[1]), 0);
	if (p[1] == 'z')
		ioBuffG[5] = ZERO;
	else
		STRCPY(ioBuffG + 5, p);
	len = (int)STRLEN(ioBuffG);
	do
		ioBuffG[len++] = ' ';
	while (len < 17);

	ioBuffG[len] = ZERO;
	if (!code)
	  len += 4;
	else
	  len += eeglStrSize(code);

	if (printit) {
		msg_puts(ioBuffG);
		if (!code)
			msg_puts(u8"NULL");
		else
			msg_outtrans(code);
	}
	return len;
}

//For Xterm >= 140 compiled with OPT_TCAP_QUERY: Obtain the actually used termcap codes from the
//terminal itself. We get them one by one to avoid a very long response string.
private int xt_index_in = 0;
private int xt_index_out = 0;

private void
req_more_codes_from_term(void) {
	Byte buffer[32];  //extra size to shut up LGTM
	int old_idx = xt_index_out;

	//Don't do anything when going to exit.
	if (isExitingG)
		return;

	//Send up to 10 more requests out than we received.  Avoid sending too
	//many, there can be a buffer overflow somewhere.
	while (xt_index_out < xt_index_in + 10 && (Unt)xt_index_out < ARRAY_LENGTH(key_names)) {
		S key = key_names[xt_index_out];

		MAY_WANT_TO_LOG_THIS;
		LOG_TRN("Requesting XT %d: %s", xt_index_out, key);
		if (key[2] != ZERO)
			SPRINTF(buffer, "\033P+q%02x%02x%02x\033\\", key[0], key[1], key[2]);
		else
			SPRINTF(buffer, "\033P+q%02x%02x\033\\", key[0], key[1]);
		out_str_nf(buffer);
		++xt_index_out;
	}

	//Send the codes out right away.
	if (xt_index_out != old_idx)
		uiOutFlush();
}

//Decode key code response from xterm:
//'<Esc>P1+r<name>=<string><Esc>\' if it is enabled/supported
//'<Esc>P0+r<Esc>\'                if it not enabled
//A "0" instead of the "1" indicates a code that isn't supported.
//Both <name> and <string> are encoded in hex.
//"code" points to the "0" or "1".
private void
got_code_from_term(S code, int len) {
# define XT_LEN 100
	Byte   name[4];
	Byte   str[XT_LEN];
	Unt i;
	int j = 0;
	int c;

	//A '1' means the code is supported, a '0' means it isn't. If it is supported, there must be a
	//'=' following When half the length is > XT_LEN we can't use it.
	if (code[0] == '1' && (code[7] == '=' || code[9] == '=') && len / 2 < XT_LEN) {
		//Get the name from the response and find it in the table.
		name[0] = hexhex2nr(code + 3);
		name[1] = hexhex2nr(code + 5);
		if (code[9] == '=')
			name[2] = hexhex2nr(code + 7);
		else
			name[2] = ZERO;
		name[3] = ZERO;
		for (i = 0; i < ARRAY_LENGTH(key_names); ++i) {
			if (STRCMP(key_names[i], name) == 0) {
				xt_index_in = i;
				break;
			}
		}

		LOG_TRN("Received XT %d: %s", xt_index_in, (char *)name);

		if (i < ARRAY_LENGTH(key_names)) {
			i = (code[7] == '=') ? 8 : 10;
			for (; (c = hexhex2nr(code + i)) >= 0; i += 2)
				str[j++] = c;
			str[j] = ZERO;
			i = find_term_bykeys(str);
			if (i != UNT
					&& name[0] == recognizedTermcodesP[i].name[0]
					&& name[1] == recognizedTermcodesP[i].name[1]
			) {
				//Existing entry with the same name and code - skip.
				lo("got_code_from_term(): Entry %c%c did not change", name[0], name[1]);
			} else {
				if (i != UNT) {
					//Delete an existing entry using the same code.
					lo("got_code_from_term(): Deleting entry %c%c with matching keys %s",
						   recognizedTermcodesP[i].name[0], recognizedTermcodesP[i].name[1], str);
					del_termcode_idx(i);
				} else
					lo("got_code_from_term(): Adding entry %c%c with keys %s", name[0], name[1], str);
				termAddRecognizedTermcode(name, str, true);
			}
		}
	}

	//May request more codes now that we received one.
	++xt_index_in;
	req_more_codes_from_term();
}

//Check if there are any unanswered requests and deal with them.
//This is called before starting an external program or getting direct
//keyboard input. We don't want responses to be sent to that program or handled as typed text.
private void
handleUnansweredRequests(void) {
	//If no codes requested or all are answered, no need to wait.
	if (xt_index_out == 0 || xt_index_out == xt_index_in)
		return;

	//Vgetc() will check for and handle any response.
	//Keep calling vpeekc() until we don't get any responses.
	++no_mapping;
	++allow_keys;
	for (;;) {
		Unt c = vpeekc();
		if (c == ZERO)       //nothing available
			break;

		//If a response is recognized it's replaced with K_IGNORE, must read it from the input
		//stream. If there is no K_IGNORE we can't do anything, break here (there might be some
		//responses further on, but we don't want to throw away any typed chars).
		if (c != K_SPECIAL && c != K_IGNORE)
			break;
		c = vgetc();
		if (c != K_IGNORE) {
			vungetc(c);
			break;
		}
	}
	--no_mapping;
	--allow_keys;
}


private int cube_value[] = {
	0x00, 0x5F, 0x87, 0xAF, 0xD7, 0xFF
};

private int grey_ramp[] = {
	0x08, 0x12, 0x1C, 0x26, 0x30, 0x3A, 0x44, 0x4E, 0x58, 0x62, 0x6C, 0x76,
	0x80, 0x8A, 0x94, 0x9E, 0xA8, 0xB2, 0xBC, 0xC6, 0xD0, 0xDA, 0xE4, 0xEE
};

private const Byte ansi_table[16][3] = {
//  R    G    B
  {  0,   0,   0}, //black
  {224,   0,   0}, //dark red
  {  0, 224,   0}, //dark green
  {224, 224,   0}, //dark yellow / brown
  {  0,   0, 224}, //dark blue
  {224,   0, 224}, //dark magenta
  {  0, 224, 224}, //dark cyan
  {224, 224, 224}, //light grey

  {128, 128, 128}, //dark grey
  {255,  64,  64}, //light red
  { 64, 255,  64}, //light green
  {255, 255,  64}, //yellow
  { 64,  64, 255}, //light blue
  {255,  64, 255}, //light magenta
  { 64, 255, 255}, //light cyan
  {255, 255, 255}, //white
};


# define ANSI_INDEX_NONE 0

pub void
ansi_color2rgb(int nr, OUT Byte *r, OUT Byte *g, OUT Byte *b, OUT Byte *ansi_idx) {
	if (nr < 16) {
		*r = ansi_table[nr][0];
		*g = ansi_table[nr][1];
		*b = ansi_table[nr][2];
		*ansi_idx = nr + 1;
	} else {
		*r = 0;
		*g = 0;
		*b = 0;
		*ansi_idx = ANSI_INDEX_NONE;
	}
}

pub void
cterm_color2rgb(int nr, Byte* r, Byte* g, Byte* b, Byte* ansi_idx) {
	int idx;

	if (nr < 16) {
		idx = nr;
		*r = ansi_table[idx][0];
		*g = ansi_table[idx][1];
		*b = ansi_table[idx][2];
		*ansi_idx = idx + 1;
	} ei (nr < 232) {
		//216 color cube
		idx = nr - 16;
		*r = cube_value[idx / 36 % 6];
		*g = cube_value[idx / 6  % 6];
		*b = cube_value[idx      % 6];
		*ansi_idx = ANSI_INDEX_NONE;
	} ei (nr < 256) {
		//24 grey scale ramp
		idx = nr - 232;
		*r = grey_ramp[idx];
		*g = grey_ramp[idx];
		*b = grey_ramp[idx];
		*ansi_idx = ANSI_INDEX_NONE;
	} else {
		*r = 0;
		*g = 0;
		*b = 0;
		*ansi_idx = ANSI_INDEX_NONE;
	}
}

//Replace K_BS by <BS> and K_DEL by <DEL>. Include any modifiers into the key and drop them.
//Return "len" adjusted for replaced codes.
pub int
term_replace_keycodes(S ta_buf, int ta_len, int len_arg) {
	int len = len_arg;
	int i;
	Unt c;

	for (i = ta_len; i < ta_len + len; ++i) {
		if (ta_buf[i] == CSI && len - i > 3 && ta_buf[i + 1] == KS_MODIFIER)    {
			Unt modifiers = ta_buf[i + 2];
			Unt key = ta_buf[i + 3];

			//Try to use the modifier to modify the key.  In any case drop the modifier.
			MEMMOVE(ta_buf + i + 1, ta_buf + i + 4, (Unt)(len - i - 3));
			len -= 3;
			if (key < 0x80)
				key = mergeModifierKey(key, &modifiers);
			ta_buf[i] = key;
		} ei (ta_buf[i] == CSI && len - i > 2) {
			c = TERMCAP2KEY(ta_buf[i + 1], ta_buf[i + 2]);
			if (c == K_DEL || c == K_KDEL || c == K_BS) {
				MEMMOVE(ta_buf + i + 1, ta_buf + i + 3, (Unt)(len - i - 2));
				if (c == K_DEL || c == K_KDEL)
					ta_buf[i] = DEL;
				else
					ta_buf[i] = Ctrl_H;
				len -= 2;
			}
		} ei (ta_buf[i] == '\r')
			ta_buf[i] = '\n';
		i += utfCharLen_len(ta_buf + i, ta_len + len - i) - 1;
	}
	return len;
}

//Try to include modifiers in the key.
//Changes "Shift-a" to 'A', "Alt-A" to 0xc0, etc.
//When "simplify" is false don't do Ctrl and Alt.
//When "simplify" is true and Ctrl or Alt is removed from modifiers set
//"didSimplify" when it's not NULL.
private int
extractModifiers(Unt key, OUT Unt* modifiers, Boole doSimplify, OUT Boole* didSimplify) {
	if ((*modifiers & MOD_MASK_SHIFT) && ASCII_ISALPHA(key)) {
		key = TOUPPER_ASC(key);
		//With <C-S-a> we keep the shift modifier. But with <S-a>, <A-S-a> and <S-A> we don't
		if (doSimplify || *modifiers == MOD_MASK_SHIFT
				|| *modifiers == (MOD_MASK_SHIFT | MOD_MASK_ALT)
				|| *modifiers == (MOD_MASK_SHIFT | MOD_MASK_META))
			*modifiers &= ~MOD_MASK_SHIFT;
	 }

	//<C-H> and <C-h> mean the same thing, always use "H"
	if ((*modifiers & MOD_MASK_CTRL) && ASCII_ISALPHA(key))
		key = TOUPPER_ASC(key);

	if (doSimplify && (*modifiers & MOD_MASK_CTRL)
		 && ((key >= '?' && key <= '_') || ASCII_ISALPHA(key))
	) {
		key = charMinusCtrl(key);
		*modifiers &= ~MOD_MASK_CTRL;
		//<C-@> is <ZERO>
		if (key == ZERO)
			key = K_ZERO;
		if (didSimplify) {
			//lo("ccc simpl misc.c 3241 key %d", key);
			//*didSimplify = true;
		}
	}

	if (doSimplify && (*modifiers & MOD_MASK_ALT) && key < 0x80) { //avoid creating a lead byte
		key |= 0x80;
		*modifiers &= ~MOD_MASK_ALT;   //remove the ALT (META) modifier
		if (didSimplify) {
			*didSimplify = true;
		}
	}

	return key;
}

//Return the modifier mask bit (MOD_MASK_*) which corresponds to the given
//modifier name ('S' for Shift, 'C' for Ctrl etc).
private int
nameToModMask(Byte c) {
	c = TOUPPER_ASC(c);
	for (int i = 0; modMaskTable[i].modMaskG != 0; i++) {
		if (c == modMaskTable[i].name)
			return modMaskTable[i].mod_flag;
	}
	return 0;
}

//Try translating a <> name at "(*srcp)[]", return the key and put modifiers in "modp".
//"srcp" is advanced to after the <> name. returns 0 if there is no match.
pub int
termFindSpecialKey(
	OUT Byte** srcp,
	OUT Unt* modp,
	Unt flags,      //FSK_ values
	OUT Boole* didSimplify //found <C-H> or <A-x>
){
	S end_of_name;
	S bp;
	int in_string = flags & FSK_IN_STRING;
	Unt modifiers;
	int bit;
	Unt key;
	Ulong   n;
	int      l;

	S src = *srcp;
	if (src[0] != '<')
		return 0;
	if (src[1] == '*')       //<*xxx>: do not simplify
		++src;

	//Find end of modifier list
	S last_dash = src;
	for (bp = src + 1; *bp == '-' || bookIsAsciiIdentifierChar(*bp); bp++) {
		if (*bp == '-') {
			last_dash = bp;
			if (bp[1] != ZERO) {
				l = utfCharLen(bp + 1);
				//Anything accepted, like <C-?>. <C-"> or <M-"> are not special in strings as " is
				//the string delimiter. With a backslash it works: <M-\">
				if (!(in_string && bp[1] == '"') && bp[l + 1] == '>')
					bp += l;
				ei (in_string && bp[1] == '\\' && bp[2] == '"' && bp[3] == '>')
					bp += 2;
			 }
		}
		if (bp[0] == 'z' && bp[1] == 'z' && bp[2] && bp[3])
			bp += 3;   //skip t_xx, xx may be '-' or '>'
		ei (STRNICMP(bp, "char-", 5) == 0) {
			readLongNumber(bp + 5, NULL, &l, STR2NR_ALL, NULL, NULL, 0, true, NULL);
			if (l == 0) {
				emsg(_(e_invalid_argument));
				return 0;
			}
			bp += l + 5;
			break;
		}
	}

	if (*bp == '>') {//found matching '>'
		end_of_name = bp + 1;

		//Which modifiers are given?
		modifiers = 0x0;
		for (bp = src + 1; bp < last_dash; bp++) {
			if (*bp != '-') {
				bit = nameToModMask(*bp);
				if (bit == 0x0)
					break;   //Illegal modifier name
				modifiers |= bit;
			}
		}

		//Legal modifier name.
		if (bp >= last_dash) {
			if (STRNICMP(last_dash + 1, "char-", 5) == 0 && ISDIGIT(last_dash[6])) {
				//<Char-123> or <Char-033> or <Char-0x33>
				readLongNumber(last_dash + 6, NULL, &l, STR2NR_ALL, NULL, &n, 0, true, NULL);
				if (l == 0) {
					emsg(_(e_invalid_argument));
					return 0;
				}
				key = (int)n;
			} else {
				int off = 1;

				//Modifier with single letter, or special key name.
				if (in_string && last_dash[1] == '\\' && last_dash[2] == '"')
					off = 2;
				l = utfCharLen(last_dash + off);
				if (modifiers != 0 && last_dash[l + off] == '>')
					key = mb_ptr2char(last_dash + off);
				else {
					key = get_special_key_code(last_dash + off);
					if ((flags & FSK_KEEP_X_KEY) == 0)
						key = handleXKeys(key);
				}
			}

			//get_special_key_code() may return ZERO for invalid special key name.
			if (key != ZERO) {
				//Only use a modifier when there is no special key code that includes the modifier.
				key = simplify_key(key, &modifiers);

				if ((flags & FSK_KEYCODE) == 0) {
					//don't want keycode, use single byte code
					if (key == K_BS)
						key = BS;
					ei (key == K_DEL || key == K_KDEL)
						key = DEL;
				} ei (key == 27 && (flags & FSK_FROM_PART) != 0) {
					//Using the Kitty key protocol, which uses K_ESC for an Esc character. For the
					//simplified keys use the Esc character and set didSimplify, then in the
					//non-simplified keys use K_ESC.
					if ((flags & FSK_SIMPLIFY) != 0) {
						if (didSimplify)
						   *didSimplify = true;
					} else
						key = K_ESC;
				}

				//Normal Key with modifier: Try to make a single byte code.
				if (!IS_SPECIAL(key))
					key = extractModifiers(
						   key, OUT &modifiers, (flags & FSK_SIMPLIFY) > 0, OUT didSimplify
					);

				*modp = modifiers;
				*srcp = end_of_name;
				return key;
			}
		}
	}
	return 0;
}


//Some keys are used with Ctrl without Shift and are still expected to be
//mapped as if Shift was pressed:
//CTRL-2 is CTRL-@
//CTRL-6 is CTRL-^
//CTRL-- is CTRL-_
//Also, unless no_reduce_keys is set then <C-H> and <C-h> mean the same thing, use "H".
//Return the possibly adjusted key.
private int
may_adjust_key_for_ctrl(int modifiers, Unt key) {
	if ((modifiers & MOD_MASK_CTRL) == 0)
		return key;

	if (ASCII_ISALPHA(key)) {
		return no_reduce_keys == 0 ? TOUPPER_ASC(key) : key;
	}
	if (key == '2')
		return '@';
	if (key == '6')
		return '^';
	if (key == '-')
		return '_';

	//On a Belgian keyboard AltGr $ is ']', on other keyboards '$' can only be
	//obtained with Shift.  Assume that '$' without shift implies a Belgian
	//keyboard, where CTRL-$ means CTRL-].
	if (key == '$' && (modifiers & MOD_MASK_SHIFT) == 0)
		return ']';

	return key;
}

//Some keys already have Shift included, pass them as normal keys.
//When Ctrl is also used <C-H> and <C-S-H> are different, but <C-S-{> should
//be <C-{>.  Same for <C-S-}> and <C-S-|>. Also for <A-S-a> and <M-S-a>.
//This includes all printable ASCII characters except a-z.
//Digits are included because with AZERTY the Shift key is used to get them.
private Unt
may_remove_shift_modifier(Unt modifiers, Unt key) {
	if ((modifiers == MOD_MASK_SHIFT
				|| modifiers == (MOD_MASK_SHIFT | MOD_MASK_ALT)
				|| modifiers == (MOD_MASK_SHIFT | MOD_MASK_META))
		 && ((key >= '!' && key <= '/')
				|| (key >= ':' && key <= 'Z')
				|| eeIsDigit(key)
				|| (key >= '[' && key <= '`')
				|| (key >= '{' && key <= '~'))
	)
		return modifiers & ~MOD_MASK_SHIFT;

	if (modifiers == (MOD_MASK_SHIFT | MOD_MASK_CTRL)
			&& (key == '{' || key == '}' || key == '|'))
		return modifiers & ~MOD_MASK_SHIFT;

	return modifiers;
}

//Try to find key "c" in the special key table. Return the index when found, -1 when not found.
pub int
termFindSpecialKey_in_table(int c) {
	for (int i = 0; i < (int)ARRAY_LENGTH(keyNamesTable); i++) {
		if (c == keyNamesTable[i].key && !keyNamesTable[i].is_alt)
			 return keyNamesTable[i].enabled ? i : -1;
	}

	return -1;
}

//Put the character sequence for "key" with "modifiers" into "dst" and return
//the resulting length.
//When "escape_ks" is true escape K_SPECIAL bytes in the character.
//The sequence is not ZERO terminated. This is how characters in a string are encoded.
pub int
special_to_buf(Unt key, Unt modifiers, int escape_ks, OUT S dst) {
	int dlen = 0;

	//Put the appropriate modifier in a string
	if (modifiers != 0) {
		dst[dlen++] = K_SPECIAL;
		dst[dlen++] = KS_MODIFIER;
		dst[dlen++] = (Byte)modifiers;
	}

	if (IS_SPECIAL(key)) {
		dst[dlen++] = K_SPECIAL;
		dst[dlen++] = KEY2TERMCAP0(key);
		dst[dlen++] = KEY2TERMCAP1(key);
	} ei (escape_ks)
		dlen = (int)(add_char2buf(key, dst + dlen) - dst);
	else
		dlen += mb_char2bytes(key, dst + dlen);

	return dlen;
}

//Try translating a <> name at "(*srcp)[]" to "dst[]".
//Return the number of characters added to "dst[]", zero for no match.
//If there is a match, "srcp" is advanced to after the <> name.
//"dst[]" must be big enough to hold the result (up to six characters)!
pub int
trans_special(
	OUT Byte** srcp,
	S dst,
	Unt flags,      //FSK_ values
	int escape_ks,   //escape K_SPECIAL bytes in the character
	OUT Boole* didSimplify  //FSK_SIMPLIFY and found <C-H> or <A-x>
){
	Unt modifiers = 0;

	Unt key = termFindSpecialKey(OUT srcp, OUT &modifiers, flags, OUT didSimplify);
	if (key == 0)
		return 0;

	return special_to_buf(key, modifiers, escape_ks, OUT dst);
}

//}}}
//{{{pty

//The stuff in this section mostly comes from the "screen" program.
//Included with permission from Juergen Weigert.
//Copied from "pty.c". "putenv.c" was used for putenv() in misc2.c.
//
//It has been modified to work better with Eegl.
//The parts that are not used in Eegl have been deleted.
//See the "screen" sources for the complete stuff.
//
//This specific version is distributed under the Eegl license (attribution by
//Juergen Weigert), the GPL applies to the original version, see the copyright notice below.

//Copyright (c) 1993
//  Juergen Weigert (jnweiger@immd4.informatik.uni-erlangen.de)
//  Michael Schroeder (mlschroe@immd4.informatik.uni-erlangen.de)
//Copyright (c) 1987 Oliver Laumann
//
//This program is free software; you can redistribute it and/or modify
//it under the terms of the GNU General Public License as published by
//the Free Software Foundation; either version 2, or (at your option)
//any later version.
//
//This program is distributed in the hope that it will be useful,
//but WITHOUT ANY WARRANTY; without even the implied warranty of
//MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//GNU General Public License for more details.
//
//You should have received a copy of the GNU General Public License
//along with this program (see the file COPYING); if not, write to the
//Free Software Foundation, Inc.,
//59 Temple Place - Suite 330, Boston, MA  02111-1307, USA

#include <signal.h>

#include <termios.h>

//#include <sys/tty.h>
//#include <sys/sioctl.h>
//#include <sys/pty.h>

//if no PTYRANGE[01] is in the config file, we pick a default
#ifndef PTYRANGE0
# define PTYRANGE0 "qprs"
#endif
#ifndef PTYRANGE1
# define PTYRANGE1 "0123456789abcdef"
#endif


//These should be in stdlib.h, but it depends on _XOPEN_SOURCE.
pub char *ptsname(int);
int unlockpt(int);
pub int grantpt(int);
int posix_openpt(int flags);

private void
initmaster(int f) {
	tcflush(f, TCIOFLUSH);
	(void)ioctl(f, TIOCEXCL, (char *) 0); //lock the pty device
}

//This causes a hang on some systems, but is required for a properly working
//pty on others. Needs to be tuned...
pub int
setup_slavepty(int fd) {
	if (fd < 0)
		return 0;
#if defined(I_PUSH) && !defined(sgi) \
	&& !defined(linux) && !defined(__osf__) && !defined(M_UNIX)
	if (ioctl(fd, I_PUSH, "ldterm") != 0)
		return -1;
#endif
	return 0;
}

pub int
openpty(char **ttyn) {
	int f;
	static Byte TtyName[32];  //used for opening a new pty-pair

	//Open all ptys with O_NOCTTY, just to be on the safe side.
	if ((f = posix_openpt(O_RDWR | O_NOCTTY | O_EXTRA)) == -1)
		return -1;

	//SIGCHLD set to SIG_DFL for grantpt() because it fork()s and exec()s pt_chmod
	S m;
	sighandler_T sigcld = motSignalHandler(SIGCHLD, SIG_DFL);
	if ((m = (S)ptsname(f)) == NULL || grantpt(f) || unlockpt(f)) {
		motSignalHandler(SIGCHLD, sigcld);
		close(f);
		return -1;
	}
	motSignalHandler(SIGCHLD, sigcld);
	copySubstrToAllocation(TtyName, (Text){m, sizeof(TtyName) - 1});
	initmaster(f);
	*ttyn = (char*)TtyName;
	return f;
}

//Call isatty(fd)
pub int
mch_isatty(int fd) {
	return isatty(fd);
}

//}}}

//}}}
//{{{ui proper

//ui.c: functions that handle the user interface.
//1. Keyboard input stuff, and a bit of windowing stuff.  These are called
//   before the machine specific stuff (mch_*) so that we can call the GUI
//   stuff instead if the GUI is running.
//2. Input buffer stuff.

pub void
ui_write(S s, int len, int console) {
	//Don't output anything in silent mode ("ex -s") unless 'verbose' set
	if (!silentModeG || p_verbose != 0) {
		mch_write(s, len);
		if (console && s[len - 1] == '\n')
			eeFsync(1);
	}
}

//When executing an external program, there may be some typed characters that
//are not consumed by it. Give them back to ui_inchar() and they are stored here for the next call.
private S ta_str = NULL;
private int ta_off;   //offset for next char to use when ta_str != NULL
private int ta_len;   //length of ta_str when it's not NULL

pub void
ui_inBytendo(S s, int len) {
	int newlen = len;
	if (ta_str)
		newlen += ta_len - ta_off;
	S new = alloc(newlen);

	if (ta_str) {
		MEMMOVE(new, ta_str + ta_off, (Unt)(ta_len - ta_off));
		MEMMOVE(new + ta_len - ta_off, s, (Unt)len);
		eeglFree(ta_str);
	} else
		{ MEMMOVE(new, s, (Unt)len); }
	ta_str = new;
	ta_len = newlen;
	ta_off = 0;
}

//Function passed to inchar_loop() to handle window resizing.
//If "check_only" is true: Return whether there was a resize.
//If "check_only" is false: Deal with the window resized.
private int
resize_func(int check_only) {
	if (check_only)
		return doResizeG;
	while (doResizeG) {
		lo("calling handleShellResize() in resize_func()");
		handleShellResize();
	}
	return false;
}

//mch_inchar(): low level input function. Get characters from the keyboard.
//Return the number of characters that are available.
//If wtime == 0 do not wait for characters.
//If wtime == n wait a short time for characters.
//If wtime == -1 wait forever for characters.
private int
mch_inchar(
	OUT S buf,
	int maxlen,
	long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
) {
	return inchar_loop(OUT buf, maxlen, wtime, changeCnt, waitForChar, resize_func);
}

//ui_inchar(): low level input function. Get characters from the keyboard.
//Return the number of characters that are available.
//If "wtime" == 0 do not wait for characters.
//If "wtime" == -1 wait forever for characters.
//If "wtime" > 0 wait "wtime" milliseconds for a character.
//
//"changeCnt" is the value of typeBufG.changeCnt iff "buf" points into
//it (null otherwise).  When typeBufG.changeCnt changes (e.g., when a message is received
//from a remote client) "buf" can no longer be used.
pub int
ui_inchar(
	OUT S buf,
	int maxlen,
	long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
){
	int      retval = 0;

	//If we are going to wait for some time or block...
	if (wtime == -1 || wtime > 100L) {
		//... allow signals to kill us.
		(void)eeHandleSignal(SIGNAL_UNBLOCK);

		//... there is no need for CTRL-C to interrupt something, don't let
		//it set gotInterruptG when it was mapped.
		if ((mapped_ctrl_c | curBook->mappedCtrlC) & get_real_state())
			 ctrl_c_interrupts = false;
	}

	//Here we call gui_inchar() or mch_inchar(), the GUI or machine-dependent
	//input function.  The functionality they implement is like this:
	//
	//while (not timed out)
	//{
	//  handle-resize;
	//  parse-queued-messages;
	//  if (waited for 'updatetime')
	//     trigger-cursorhold;
	//  ui_wait_for_chars_or_timer()
	//  if (character available)
	//    break;
	//}
	//
	//ui_wait_for_chars_or_timer() does:
	//
	//while (not timed out)
	//{
	//   if (anyTimerTriggered)
	//       invokeTimerCallback;
	//   waitForCharacter();
	//   if (character available)
	//       break;
	//}
	//
	//wait-for-character() does:
	//while (not timed out)
	//{
	//   Wait for event;
	//   if (something on channel)
	//       read/write channel;
	//    ei (resized)
	//       handleResize();
	//    ei (system event)
	//       dealWithSystemEvent;
	//    ei (character available)
	//       break;
	//}

	retval = mch_inchar(OUT buf, maxlen, wtime, changeCnt);

	if (wtime == -1 || wtime > 100L) {
		//block SIGHUP et al.
		(void)eeHandleSignal(SIGNAL_BLOCK);
	}

	ctrl_c_interrupts = true;
	return retval;
}

//Common code for mch_inchar() and gui_inchar(): Wait for a while or indefinitely until
//characters are available, dealing with timers and messages on channels.
//"buf" may be NULL if the available characters are not to be returned, only check if they are
//available.
//Return the number of characters that are available.
//If "wtime" == 0 do not wait for characters.
//If "wtime" == n wait a short time for characters.
//If "wtime" == -1 wait forever for characters.
private int
inchar_loop(
	OUT S buf,
	int maxlen,
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt,
	WaitFn wait_func,
	int (*resize_func)(int check_only)
){
	Boole interrupted = false;
	int did_call_wait_func = false;
	int did_start_blocking = false;
	Long wait_time;
	Long elapsed_time = 0;
	Elapsed start;
	timespec_get(OUT &start, TIME_UTC);

	//repeat until we got a character or waited long enough
	for (;;) {
		//Check if portal changed size while we were busy, perhaps the ":set
		//columns=99" command was used.
		if (resize_func)
			resize_func(false);

		//Only process messages when waiting.
		if (wtime != 0) {
			parse_queued_messages();
			//If input was put directly in typeahead buffer bail out here.
			if (typebuf_changed(changeCnt))
				return 0;
		}
		if (wtime < 0 && did_start_blocking)
			//blocking and already waited for p_ut
			wait_time = -1;
		else {
			if (wtime >= 0)
				wait_time = wtime;
			else
				//going to block after p_ut
				wait_time = p_ut;
			elapsed_time = motElapsedMs(start);
			wait_time -= elapsed_time;

			//If the waiting time is now zero or less, we timed out. However, loop at least once to
			//check for characters and events. Matters when "wtime" is zero.
			if (wait_time <= 0 && did_call_wait_func) {
				if (wtime >= 0)
					//no character available within "wtime"
					return 0;

				//No character available within 'updatetime'.
				did_start_blocking = true;
				if (trigger_cursorhold() && maxlen >= 3 && !typebuf_changed(changeCnt)) {
					//Put K_CURSORHOLD in the input buffer or return it.
					if (!buf) {
						Byte ibuf[3];
						ibuf[0] = CSI;
						ibuf[1] = KS_EXTRA;
						ibuf[2] = (int)KE_CURSORHOLD;
						add_to_input_buf(ibuf, 3);
					} else {
						buf[0] = K_SPECIAL;
						buf[1] = KS_EXTRA;
						buf[2] = (int)KE_CURSORHOLD;
					}
					return 3;
				}

				//There is no character available within 'updatetime' seconds: flush all the swap
				//files to disk. Also done when interrupted by SIGWINCH.
				before_blocking();
				continue;
			}
		}

		if (wait_time < 0 || wait_time > 100L) {
			//Checking if a job ended requires polling. Do this at least every 100 msec.
			if (has_pending_job())
				wait_time = 100L;

			//If there is readahead then parse_queued_messages() timed out and
			//we should call it again soon.
			if (channel_any_readahead())
				wait_time = 10L;
		}

		//Wait for a character to be typed or another event, such as the winch
		//signal or an event on the monitored file descriptors.
		did_call_wait_func = true;
		if (wait_func(wait_time, &interrupted, false)) {
			//If input was put directly in typeahead buffer bail out here.
			if (typebuf_changed(changeCnt))
				return 0;

			//We might have something to return now.
			if (!buf) {
				//"buf" is NULL, we were just waiting, not actually getting input.
				return input_available();
			}

			int len = read_from_input_buf(buf, (long)maxlen);
			if (len > 0) { //here we get raw keyboard input
				return len;
			}
			continue;
		}
		//Timed out or interrupted with no character available.

		//estimate the elapsed time
		elapsed_time += wait_time;

		if ((resize_func && resize_func(true))
				|| interrupted
				|| wait_time > 0
				|| (wtime < 0 && !did_start_blocking)
		)
			//no character available, but something to be done, keep going
			continue;

		//no character available or interrupted, return zero
		break;
	}
	return 0;
}

//Wait for a timer to fire or "wait_func" to return non-zero.
//Return OK when something was read. Return FAIL when it timed out or was interrupted.
private int
ui_wait_for_chars_or_timer(
	Long wtime,
	WaitFn wait_func,
	OUT Boole* interrupted,
	int ignore_input
){
	Long remaining = wtime;
	int changeCnt = typeBufG.changeCnt;
	int brief_wait = false;

	//When waiting very briefly don't trigger timers.
	if (wtime >= 0 && wtime < 10L)
		return wait_func(wtime, NULL, ignore_input);

	while (wtime < 0 || remaining > 0) {
		//Trigger timers and then get the time in wtime until the next one is due. Wait up to that
		//time.
		int due_time = check_due_timer();
		if (typeBufG.changeCnt != changeCnt) {
			//timer may have used feedkeys()
			return FAIL;
		}
		if (due_time <= 0 || (wtime > 0 && due_time > remaining))
			due_time = remaining;
		if ((due_time < 0 || due_time > 10L) && (has_pending_job() || channel_any_readahead())) {
			//There is a pending job or channel, should return soon in order
			//to handle them ASAP. Do check for input briefly.
			due_time = 10L;
			brief_wait = true;
		}
		if (wait_func(due_time, interrupted, ignore_input))
			return OK;
		if ((interrupted && *interrupted) || brief_wait)
			//Nothing available, but need to return so that side effects get
			//handled, such as handling a message on a channel.
			return FAIL;
		if (wtime > 0)
			 remaining -= due_time;
	}
	return FAIL;
}
//Wait "msec" msec until a character is available from the mouse or keyboard or from inbuf[].
//"msec" == -1 will block forever.
//for "ignore_input" see WaitForCharOr().
//"interrupted" (if not NULL) is set to true when no character is available
//but something else needs to be done.
private Boole
waitForCharOrMouse(Long msec, OUT Boole* interrupted, Boole ignore_input) {
	if (!ignore_input && input_available())       //something in inbuf[]
		return 1;

	int avail = uiRealWaitForChar(read_cmd_fd, msec, OUT interrupted);
	if (avail == 0 && !ignore_input && input_available())
		return 1;

	return avail;
}

//Wait "msec" msec until a character is available from the mouse, keyboard, from inbuf[].
//"msec" == -1 will block forever.
//Invokes timer callbacks when needed.
//When "ignore_input" is true even check for pending input when input is already available.
//"interrupted" (if not NULL) is set to true when no character is available
//but something else needs to be done.
//Return true when a character is available.
//When a GUI is being used, this will never get called -- webb
pub Boole
waitForChar(long msec, OUT Boole* interrupted, Boole ignore_input) {
	return ui_wait_for_chars_or_timer(msec, waitForCharOrMouse, interrupted, ignore_input) == OK;
}

//Return true if a character is available.
private Boole
mch_char_avail(void) {
	return waitForChar(0L, NULL, false);
}

//Return non-zero if a character is available.
pub int
ui_char_avail(void) {
	return mch_char_avail();
}

//Delay for the given number of milliseconds. If ignoreinput is false then we
//cancel the delay if a key is hit.
pub void
ui_delay(Long msec_arg, Boole ignoreinput) {
	Long msec = msec_arg;

	if (ui_delay_for_testing > 0)
		msec = ui_delay_for_testing;
	lo("ui_delay(%ld)", msec);
	mch_delay(msec, ignoreinput ? MCH_DELAY_IGNOREINPUT : 0);
}

//Try to get the current Eegl shell size. Put the result in visibleRowsG and visibleColsG.
//Use the new sizes as defaults for @columns and @lines. Return OK when size could be
//determined, FAIL otherwise.
pub int
uiGetWindowSize(void) {
	int retval = mch_get_shellsize();
	check_shellsize();
	return retval;
}

//Set the size of the Eegl shell according to visibleRowsG and visibleColsG, if possible.
//The mch_set_shellsize() function will try to set the new size. If this is not possible,
//it will adjust visibleRowsG and visibleColsG.
pub void
ui_set_shellsize(int) {
	mch_set_shellsize();
}

pub void
ui_breakcheck(void) {
	ui_breakcheck_force(false);
}

//When "force" is true also check when the terminal is not in raw mode.
//This is useful to read input on channels.
pub void
ui_breakcheck_force(Boole force) {
	static Boole recursive = false;
	int save_updating_screen = updating_screen;

	//We could be called recursively if stderr is redirected, calling
	//fill_input_buf() calls termSetMode() when stdin isn't a tty.  termSetMode()
	//calls vgetorpeek() which calls ui_breakcheck() again.
	if (recursive)
		return;
	recursive = true;

	//We do not want gui_resize_shell() to redraw the screen here.
	++updating_screen;

	motBreakCheck(force);

	if (save_updating_screen)
		updating_screen = true;
	else
		drawAfterUpdatingScreen(false);

	recursive = false;
}

//////////////////////////////////////////////////////////////////////////////
//Functions that handle the input buffer.
//
//The input characters are buffered to be able to check for a CTRL-C. This should be done with
//signals, but I don't know how to do that in a portable way for a tty in RAW mode.
//
//For the client-server code in the console the received keys are put in the input buffer.


//Internal typeahead buffer. Includes extra space for long key code descriptions which would
//otherwise overflow.  The buffer is considered full when only this extra space (or part of it)
//remains.
# define INBUFLEN 4096

private Byte inbuf[INBUFLEN + MAX_KEY_CODE_LEN];
private int inbufcount = 0;       //number of chars in inbuf[]

//eeIsInputBufFull(), eeIsInputBufEmpty(), add_to_input_buf(), and
//trash_input_buf() are functions for manipulating the input buffer.  These
//are used by the gui_* calls when a GUI is used to handle keyboard input.

pub int
eeIsInputBufFull(void) {
	return inbufcount >= INBUFLEN;
}

pub int
eeIsInputBufEmpty(void) {
	return inbufcount == 0;
}

//Return the current contents of the input buffer and make it empty.
//The returned pointer must be passed to set_input_buf() later.
pub S
get_input_buf(void) {
	//We use an arraylist to store the data pointer and the length.
	ArrayList* gap = ALLOC_ONE(ArrayList);
	if (gap) {
		//Add one to avoid a zero size.
		gap->c = alloc(inbufcount + 1);
		MEMMOVE(gap->c, inbuf, (Unt)inbufcount);
		gap->len = inbufcount;
	}
	trash_input_buf();
	return (S)gap;
}

//Restore the input buffer with a pointer returned from get_input_buf(). The allocated memory is
//freed, this only works once! When "overwrite" is false input typed later is kept.
pub void
set_input_buf(S p, Boole overwrite) {
	ArrayList   *gap = (ArrayList *)p;
	if (!gap)
		return;

	if (gap->c) {
		if (overwrite || inbufcount + gap->len >= INBUFLEN) {
			MEMMOVE(inbuf, gap->c, gap->len);
			inbufcount = gap->len;
		} else {
			MEMMOVE(inbuf + gap->len, inbuf, inbufcount);
			MEMMOVE(inbuf, gap->c, gap->len);
			inbufcount += gap->len;
		}
		eeglFree(gap->c);
	}
	eeglFree(gap);
}

//Add the given bytes to the input buffer Special keys start with CSI. A real CSI must have
//been translated to CSI KS_EXTRA KE_CSI.  K_SPECIAL doesn't require translation.
pub void
add_to_input_buf(S s, int len) {
	if (inbufcount + len > INBUFLEN + MAX_KEY_CODE_LEN)
		 return;       //Shouldn't ever happen!

	while (len--)
		inbuf[inbufcount++] = *s++;
}

//Add "str[len]" to the input buffer while escaping CSI bytes.
pub void
add_to_input_buf_csi(S str, int len) {
	Byte buf[2];

	for (int i = 0; i < len; ++i) {
		add_to_input_buf(str + i, 1);
		if (str[i] == CSI) {
			//Turn CSI into K_CSI.
			buf[0] = KS_EXTRA;
			buf[1] = (int)KE_CSI;
			add_to_input_buf(buf, 2);
		}
	}
}

//Remove everything from the input buffer. Called when ^C is found.
private void
trash_input_buf(void) {
	inbufcount = 0;
}

pub void
f_test_feedinput(Arr(Var) argvars, Var*) {
	S val = convertVarToStringSingleUse(&argvars[0]);
	if (val) {
		trash_input_buf();
		add_to_input_buf_csi(val, (int)STRLEN(val));
	}
}

//Read as much data from the input buffer as possible up to maxlen, and store it in buf.
pub int
read_from_input_buf(S buf, long maxlen) {
	if (inbufcount == 0)   //if the buffer is empty, fill it
		fill_input_buf(true);
	if (maxlen > inbufcount)
		maxlen = inbufcount;
	MEMMOVE(buf, inbuf, (Unt)maxlen);
	inbufcount -= maxlen;
	//check "maxlen" to avoid clang warning
	if (inbufcount > 0 && maxlen > 0)
		MEMMOVE(inbuf, inbuf + maxlen, (Unt)inbufcount);
	return (int)maxlen;
}

pub void
fill_input_buf(Boole exit_on_error) {
	int try;
	static int   did_read_something = false;
	static S rest = NULL;       //unconverted rest of previous read
	static int   restlen = 0;
	int unconverted;

	if (eeIsInputBufFull())
		return;
	//Fill_input_buf() is only called when we really need a character.
	//If we can't get any, but there is some in the buffer, just return.
	//If we can't get any, and there isn't any in the buffer, we give up and exit Eegl.
	if (rest) {
		//Use remainder of previous call, starts with an invalid character
		//that may become valid when reading more.
		if (restlen > INBUFLEN - inbufcount)
			unconverted = INBUFLEN - inbufcount;
		else
			unconverted = restlen;
		MEMMOVE(inbuf + inbufcount, rest, unconverted);

		if (unconverted == restlen)
			EE_CLEAR(rest);
		else {
			restlen -= unconverted;
			MEMMOVE(rest, rest + unconverted, restlen);
		}
		inbufcount += unconverted;
	} else
		unconverted = 0;

	int len = 0;
	for (try = 0; try < 100; ++try)  {
		Unt readlen = (Unt)(INBUFLEN - inbufcount);
		len = read(read_cmd_fd, (char *)inbuf + inbufcount, readlen);
		if (len > 0) {
			inbuf[inbufcount + len] = ZERO;
			lo("raw key input: \"%s\" len %d", inbuf, len);
		}

		if (len > 0 || gotInterruptG)
			break;
		//If reading stdin results in an error, continue reading stderr.
		//This helps when using "foo | xargs eegl".
		if (!did_read_something && !isatty(read_cmd_fd) && read_cmd_fd == 0) {
			 int m = cur_tmode;

			 //We probably set the wrong file descriptor to raw mode.  Switch
			 //back to cooked mode, use another descriptor and set the mode to what it was.
			 termSetMode(TMODE_COOK);
			 //Use stderr for stdin, also works for shell commands.
			 close(0);
			 (void)dup(2);
			 termSetMode(m);
		}
		if (!exit_on_error)
			return;
	}
	if (len <= 0 && !gotInterruptG)
		read_error_exit();
	if (len > 0)
		did_read_something = true;
	if (gotInterruptG) {
		//Interrupted, pretend a CTRL-C was typed.
		inbuf[0] = 3;
		inbufcount = 1;
	} else {
		while (len > 0) {
			//If a CTRL-C was typed, remove it from the buffer and set gotInterruptG. Also recognize
			//CTRL-C with modifyOtherKeys set, lower and upper case, in two forms.
			//If terminal key protocols are in use, we expect to receive
			//Ctrl_C as an escape sequence, ignore a raw Ctrl_C as this could be paste data.
			if (ctrl_c_interrupts
			  && ((len >= 10 && STRNCMP(inbuf + inbufcount, "\033[27;5;99~", 10) == 0)
				  || (len >= 10 && STRNCMP(inbuf + inbufcount, "\033[27;5;67~", 10) == 0)
				  || (len >= 7 && STRNCMP(inbuf + inbufcount, "\033[99;5u", 7) == 0)
				  || (len >= 7 && STRNCMP(inbuf + inbufcount, "\033[67;5u", 7) == 0))
			) {
				//remove everything typed before the CTRL-C
				MEMMOVE(inbuf, inbuf + inbufcount, (Unt)(len));
				inbufcount = 0;
				gotInterruptG = true;
			}
			--len;
			++inbufcount;
	  }
	}
}

//Exit because of an input read error.
private void
read_error_exit(void) {
	if (silentModeG)   //Normal way to exit for "ex -s"
		exitEegl(0);
	STRCPY(ioBuffG, _("Eegl: Error reading input, exiting...\n"));
	uiPreserveFilesAndExit();
}

pub void
ui_cursor_shape(void) {
	ui_cursor_shape_forced(false);
}

//Check bounds for column number
pub Unt
check_col(Unt col) {
	if ((int)col >= screenLinesColsG)
		return screenLinesColsG - 1;
	return col;
}

//Check bounds for row number
pub Unt
check_row(Unt row) {
	if ((int)row >= screenLinesRowsG)
		return screenLinesRowsG - 1;
	return row;
}

//Return length of line "lnum" in screen cells for horizontal scrolling.
pub long
scroll_line_len(LineNr lnum) {
	S p = ml_get(lnum);
	ColNr   col = 0;

	if (*p != ZERO) {
		for (;;) {
			int       w = chartabsize(p, col);
			MB_PTR_ADV(p);
			if (*p == ZERO)      //don't count the last character
				break;
			col += w;
		}
	}
	return col;
}

//Find the longest visible line number.  This is used for horizontal
//scrolling.  If this is not possible (or not desired, by setting 'h' in
//"guioptions") then the current line number is returned.
pub LineNr
ui_find_longest_lnum(void) {
	LineNr ret = 0;

	//Calculate maximum for horizontal scrollbar.  Check for reasonable
	//line numbers, topline and botline can be invalid when displaying is postponed.
	if (
		 curPor->topLine <= curPor->cursor.lnum
		 && curPor->bottomLine > curPor->cursor.lnum
		 && curPor->bottomLine <= curBook->mem.lineCount + 1
	) {
		long n;
		long max = 0;

		//Use maximum of all visible lines.  Remember the lnum of the
		//longest line, closest to the cursor line.  Used when scrolling below.
		for (LineNr lnum = curPor->topLine; lnum < curPor->bottomLine; ++lnum) {
			n = scroll_line_len(lnum);
			if (n > max) {
				max = n;
				ret = lnum;
			} ei (n == max && abs((int)(lnum - curPor->cursor.lnum))
						  < abs((int)(ret - curPor->cursor.lnum)))
				ret = lnum;
		}
	} else
		//Use cursor line only.
		ret = curPor->cursor.lnum;

	return ret;
}

//Called when focus changed.
pub void
ui_focus_change(int in_focus) {  //true if focus gained.
	static time_t   last_time = (time_t)0;
	int need_redraw = false;

	//When activated: Check if any file was modified outside of Eegl. Only do this when not done
	//within the last two seconds (could get several events in a row).
	if (in_focus && last_time + 2 < time(NULL)) {
		need_redraw = check_timestamps( false);
		last_time = time(NULL);
	}

	//Fire the focus gained/lost autocommand.
	need_redraw |= applyAutocomms(in_focus ? EVENT_FOCUSGAINED
				: EVENT_FOCUSLOST, NULL, NULL, false, curBook);

	if (need_redraw)
		redraw_after_callback(true, true);
}

//Report the windows size "rows" and "cols" to tty "fd".
pub int
mch_report_winsize(int fd, int rows, int cols) {
	int retval = -1;

	if (fd < 0)
		return FAIL;

# if defined(TIOCSWINSZ)
	struct winsize ws;

	ws.ws_col = cols;
	ws.ws_row = rows;

	//calculate and set tty pixel size
	CellSize cs;
	mch_calc_cell_size(&cs);

	if (cs.cs_xpixel == -1) {
		//failed get pixel size.
		ws.ws_xpixel = 0;
		ws.ws_ypixel = 0;
	} else {
		ws.ws_xpixel = cols * cs.cs_xpixel;
		ws.ws_ypixel = rows * cs.cs_ypixel;
	}

	retval = ioctl(fd, TIOCSWINSZ, &ws);
	lo("ioctl(TIOCSWINSZ) %s", retval == 0 ? "success" : "failed");
# elif defined(TIOCSSIZE)
	struct ttysize ts;

	ts.ts_cols = cols;
	ts.ts_lines = rows;
	retval = ioctl(fd, TIOCSSIZE, &ts);
	lo("ioctl(TIOCSSIZE) %s", retval == 0 ? "success" : "failed");
# endif
	return retval == 0 ? OK : FAIL;
}

//Try to set the window size to visibleRowsG and visibleColsG.
pub void
mch_set_shellsize(void) {
	if (*termCodesG[KS_CWS] != ZERO) {
		//NOTE: if you get an error here that term_set_winsize() is undefined, check the output of
		//configure.  It could probably not find a ncurses, termcap or termlib library.
		term_set_winsize((int)visibleRowsG, (int)visibleColsG);
		uiOutFlush();
		drawResetCursorPosition();         //don't know where cursor is now
	}
}

//Try to get the current terminal cell size. On failure, returns -1x-1
pub void
mch_calc_cell_size(CellSize* cs_out) {
	//get current tty size.
	struct winsize ws;
	int fd = 1;
	int retval = -1;
	retval = ioctl(fd, TIOCGWINSZ, &ws);

	lo("ioctl(TIOCGWINSZ) %s", retval == 0 ? "success" : "failed");

	if (retval == -1 || ws.ws_col == 0 || ws.ws_row == 0) {
		cs_out->cs_xpixel = -1;
		cs_out->cs_ypixel = -1;
		return;
	}

	//calculate parent tty's pixel per cell.
	int x_cell_size = ws.ws_xpixel / ws.ws_col;
	int y_cell_size = ws.ws_ypixel / ws.ws_row;

	//calculate current tty's pixel
	cs_out->cs_xpixel = x_cell_size;
	cs_out->cs_ypixel = y_cell_size;

	lo("Got cell pixel size with TIOCGWINSZ: %d x %d", x_cell_size, y_cell_size);
}

//Try to get the current window size:
//1. with an ioctl(), most accurate method
//2. from the environment variables LINES and COLUMNS
//3. from the termcap
//4. keep using the old values
//Return OK when size could be determined, FAIL otherwise.
pub int
mch_get_shellsize(void) {
	long   rows = 0;
	long   columns = 0;
	S p;

	//1. try using an ioctl. It is the most accurate method.
	//Try using TIOCGWINSZ first, some systems that have it also define
	//TIOCGSIZE but don't have a struct ttysize.
# ifdef TIOCGWINSZ
	{
	struct winsize ws;
	int fd = 1;

	//When stdout is not a tty, use stdin for the ioctl().
	if (!isatty(fd) && isatty(read_cmd_fd))
		 fd = read_cmd_fd;
	if (ioctl(fd, TIOCGWINSZ, &ws) == 0) {
		 columns = ws.ws_col;
		 rows = ws.ws_row;
		 lo("Got size with TIOCGWINSZ: %ld x %ld", columns, rows);
	}
	 }
# else //TIOCGWINSZ
#  ifdef TIOCGSIZE
	 {
	struct ttysize   ts;
	int fd = 1;

	//When stdout is not a tty, use stdin for the ioctl().
	if (!isatty(fd) && isatty(read_cmd_fd))
		fd = read_cmd_fd;
	if (ioctl(fd, TIOCGSIZE, &ts) == 0) {
		columns = ts.ts_cols;
		rows = ts.ts_lines;
		lo("Got size with TIOCGSIZE: %ld x %ld", columns, rows);
	}
	}
#  endif //TIOCGSIZE
# endif //TIOCGWINSZ

	//2. get size from environment
	if (columns == 0 || rows == 0) {
		if ((p = (S)getenv("LINEu8"))) {
			rows = atoi((char *)p);
			lo("Got 'lines' from $LINES: %ld", rows);
		}
		if ((p = (S)getenv("COLUMNu8"))) {
			columns = atoi((char *)p);
			lo("Got 'columns' from $COLUMNS: %ld", columns);
		}
	}

	//3. try reading "co" and "li" entries from termcap
	if (columns == 0 || rows == 0) {
		getlinecol(&columns, &rows);
		lo("Got size from termcap: %ld x %ld", columns, rows);
	}

	//4. If everything fails, use the old values
	if (columns <= 0 || rows <= 0)
		return FAIL;

	visibleRowsG = rows;
	visibleColsG = columns;
	clampScreenSize();
	return OK;
}

//}}}
//{{{tabpanel

//The panel with the list of tabs on the left

private void do_by_tplmode(Unt tplmode, Unt col_start, Unt col_end,
	OUT Unt* pcurtab_row, OUT Unt* tabNr);

//set pcurtab_row. don't redraw tabpanel.
#define TPLMODE_GET_CURTAB_ROW 0
//set ptabNr. don't redraw tabpanel.
#define TPLMODE_GET_TAB_NR     1
//redraw tabpanel.
#define TPLMODE_REDRAW         2

#define TPL_FILLCHAR      ' '

#define VERT_LEN    1

//tabPanelAlignS's values
#define ALIGN_LEFT  0
#define ALIGN_RIGHT 1

private int opt_scope = OPT_LOCAL;
private int tabPanelAlignS = ALIGN_LEFT;
private int tpl_columns = 20;
private int tpl_is_vert = false;

pub int
uiValidateTabpanelopt(S new) {
	if (!new) {
		return OK;
	}

	int      new_align = ALIGN_LEFT;
	int      new_columns = 20;
	int      new_is_vert = false;

	S p = new;
	while (*p != ZERO) {
		if (STRNCMP(p, "align:", 6) == 0) {
			p += 6;
			if (STRNCMP(p, "left", 4) == 0) {
				p += 4;
				new_align = ALIGN_LEFT;
			} ei (STRNCMP(p, "right", 5) == 0) {
				p += 5;
				new_align = ALIGN_RIGHT;
			} else
				return FAIL;
		} ei (STRNCMP(p, "columns:", 8) == 0 && ISDIGIT(p[8])) {
			p += 8;
			new_columns = parseLong(&p);
		} ei (STRNCMP(p, "vert", 4) == 0) {
			p += 4;
			new_is_vert = true;
		}

		if (*p != ',' && *p != ZERO)
			return FAIL;
		if (*p == ',')
			++p;
	}
	tabPanelAlignS = new_align;
	tpl_columns = new_columns;
	tpl_is_vert = new_is_vert;

	shell_new_columns();
	return OK;
}

//Return the width of tabpanel.
pub int
tabpanel_width(void) {
	if (p_stpl) {
		if (!firstTabG || !firstTabG->next)
			return 0;
	} else {
		return 0;
	}
	if (visibleColsG < tpl_columns)
		return 0;
	else
		return tpl_columns;
}

//Return the offset of a portal considering the width of tabpanel.
pub int
tabpanel_leftcol(void) {
	return tabPanelAlignS == ALIGN_RIGHT ? 0 : tabpanel_width();
}

//draw the tabpanel.
pub void
draw_tabpanel(void) {
	int saved_keyWasTypedG = keyWasTypedG;
	int saved_gotInterruptG = gotInterruptG;
	Unt maxwidth = tabpanel_width();
	char vsDecoFlags = getDecoFlags(HILITE_VertSplit);
	Unt curtab_row = 0;
	Boole is_right = tabPanelAlignS == ALIGN_RIGHT;

	if (maxwidth == 0)
		return;

	//Reset gotInterruptG to avoid bookRenderStatusLine() isn't evaluted.
	gotInterruptG = false;

	if (tpl_is_vert) {
		if (is_right) {
			//draw main contents in tabpanel
			do_by_tplmode(
				TPLMODE_GET_CURTAB_ROW, VERT_LEN, maxwidth - VERT_LEN, OUT &curtab_row, NULL
			);
			do_by_tplmode(TPLMODE_REDRAW, VERT_LEN, maxwidth, OUT &curtab_row, NULL);
			//draw vert separator in tabpanel
			for (Unt vsrow = 0; vsrow < commlineRowG; vsrow++)
				screen_putchar(fillCharsG.tpl_vert, vsrow, topframeG->width, vsDecoFlags);
		} else {
			//draw main contents in tabpanel
			do_by_tplmode(TPLMODE_GET_CURTAB_ROW, 0, maxwidth - VERT_LEN, OUT &curtab_row, NULL);
			do_by_tplmode(TPLMODE_REDRAW, 0, maxwidth - VERT_LEN, OUT &curtab_row, NULL);
			//draw vert separator in tabpanel
			for (Unt vsrow = 0; vsrow < commlineRowG; vsrow++)
				screen_putchar(fillCharsG.tpl_vert, vsrow, maxwidth - VERT_LEN, vsDecoFlags);
		}
	} else {
		do_by_tplmode(TPLMODE_GET_CURTAB_ROW, 0, maxwidth, OUT &curtab_row, NULL);
		do_by_tplmode(TPLMODE_REDRAW, 0, maxwidth, OUT &curtab_row, NULL);
	}

	gotInterruptG |= saved_gotInterruptG;

	//A user function may reset keyWasTypedG, restore it.
	keyWasTypedG = saved_keyWasTypedG;

	needRedrawTabpanelG = false;
}

//Return tabNr when clicking and dragging in tabpanel. UNT if not found.
pub Unt
get_tabNr_on_tabpanel(void) {
	Unt maxwidth = tabpanel_width();

	if (maxwidth == 0)
		return UNT;

	Unt curtab_row = 0;
	Unt tabNr = 0;
	do_by_tplmode(TPLMODE_GET_CURTAB_ROW, 0, maxwidth, OUT &curtab_row, NULL);
	do_by_tplmode(TPLMODE_GET_TAB_NR, 0, maxwidth, OUT &curtab_row, OUT &tabNr);

	return tabNr;
}

//Fill tailing area between {start_row} and {end_row - 1}.
private void
fillRowsWithTwoCharsWithTailingArea(
	int tplmode,
	int row_start,
	int row_end,
	int col_start,
	int col_end,
	Decoration deco
) {
	int is_right = tabPanelAlignS == ALIGN_RIGHT;
	if (tplmode == TPLMODE_REDRAW)
		fillRowsWithTwoChars(
			row_start, row_end,
			(is_right ? topframeG->width : 0) + col_start,
			(is_right ? topframeG->width : 0) + col_end,
			TPL_FILLCHAR, TPL_FILLCHAR, deco
		);
}

private void
drawTextLen_for_tabpanel(
	Unt tplmode,
	S p,
	Unt len,
	Decoration deco,
	Tabpanel* tapa
){
	Unt chcells;
	Byte buf[IOSIZE];
	S temp;

	for (Unt j = 0; j < len;) {
		if (tplmode != TPLMODE_GET_CURTAB_ROW && tapa->maxrow + tapa->offsetrow <= *tapa->prow)
			break;

		if (p[j] == '\n' || p[j] == '\r') {
			//fill the tailing area of current row.
			if (*tapa->prow >= tapa->offsetrow && *tapa->prow < tapa->offsetrow + tapa->maxrow) {
				fillRowsWithTwoCharsWithTailingArea(tplmode,
					*tapa->prow - tapa->offsetrow,
					*tapa->prow - tapa->offsetrow + 1,
					*tapa->pcol, tapa->col_end, deco
				);
			}
			(*tapa->prow)++;
			*tapa->pcol = tapa->col_start;
			j++;
		} else {
			Unt charLen = utfCharLen(p + j);

			for (Unt k = 0; k < charLen; k++)
				buf[k] = p[j + k];
			buf[charLen] = ZERO;
			j += charLen;

			//Make all characters printable.
			temp = sanitizeStr(buf);
			if (temp != NULL) {
				copySubstrToAllocation(buf, (Text){temp, sizeof(buf) - 1});
				eeglFree(temp);
			}

			chcells = mb_ptr2cells(buf);

			if (tapa->col_end < (*tapa->pcol) + chcells) {
				//fill the tailing area of current row.
				if (*tapa->prow >= tapa->offsetrow && *tapa->prow - tapa->offsetrow < tapa->maxrow)
					fillRowsWithTwoCharsWithTailingArea(
						tplmode,
						*tapa->prow - tapa->offsetrow,
						*tapa->prow - tapa->offsetrow + 1,
						*tapa->pcol, tapa->col_end, deco
					);
				*tapa->pcol = tapa->col_end;

				if (tapa->col_end < chcells)
					break;
			}

			if (*tapa->pcol + chcells <= tapa->col_end) {
				int off = (tabPanelAlignS == ALIGN_RIGHT) ? topframeG->width : 0;
				if (TPLMODE_REDRAW == tplmode
						&& (  *tapa->prow >= tapa->offsetrow
						   && *tapa->prow < tapa->offsetrow + tapa->maxrow)
				)
					drawText(buf, *tapa->prow - tapa->offsetrow, *tapa->pcol + off, deco.flags);
				*tapa->pcol += chcells;
			}
		}
	}
}

//default tabpanel drawing behavior if 'tabpanel' option is empty.
private void
draw_tabpanel_default(int tplmode, Tabpanel* tapa) {
	int modified;
	Unt countPortals;
	Unt len = 0;
	Byte buf[2] = { ZERO, ZERO };

	modified = false;
	for (countPortals = 0; tapa->po; tapa->po = tapa->po->next, ++countPortals) {
		if (bookWasChanged(tapa->po->book)) {
			modified = true;
			break;
		}
	}
	Decoration defaultDeco = getFullDecoration(0);

	if (modified || countPortals > 1) {
		if (countPortals > 1) {
			eeSnprintf(nameBuffG, MAXPATHL, "%d", countPortals);
			len = (Unt)STRLEN(nameBuffG);
			drawTextLen_for_tabpanel(tplmode, nameBuffG, len, getFullDecoration(HILITE_OutputOfAutocmd), tapa);
		}
		if (modified) {
			buf[0] = '+';
			drawTextLen_for_tabpanel(tplmode, buf, 1, defaultDeco, tapa);
		}

		buf[0] = TPL_FILLCHAR;
		drawTextLen_for_tabpanel(tplmode, buf, 1, defaultDeco, tapa);
	}

	drawGetTranslatedBookName(tapa->currPort->book);
	shorten_dir(nameBuffG);
	len = (int)STRLEN(nameBuffG);
	drawTextLen_for_tabpanel(tplmode, nameBuffG, len, getFullDecoration(0), tapa);

	//fill the tailing area of current row.
	if (*tapa->prow >= tapa->offsetrow && *tapa->prow < tapa->offsetrow + tapa->maxrow) {
		fillRowsWithTwoCharsWithTailingArea(
			tplmode, *tapa->prow - tapa->offsetrow, *tapa->prow - tapa->offsetrow + 1,
			*tapa->pcol, tapa->col_end, defaultDeco
		);
	}
	*tapa->pcol = tapa->col_end;
}

//default tabpanel drawing behavior if @tabpanel option is NOT empty.
private void
drawTabpanelUserdefined(int tplmode, Tabpanel* tapa) {
	Byte buf[IOSIZE];

	//Temporarily reset @diff, we don't want a side effect from moving the cursor away & back
	Boole diffSaved = tapa->currPort->o.diff;
	tapa->currPort->o.diff = false;

	//Make a copy, because the statusline may include a function call that
	//might change the option value and free the memory.
	S p = copyStr(tapa->user_defined);

	bookRenderStatusLine(tapa->currPort, buf, sizeof(buf),
		p, STATLINE_TABPANEL, opt_scope,
		TPL_FILLCHAR, tapa->col_end - tapa->col_start
	);

	eeglFree(p);
	tapa->currPort->o.diff = diffSaved;

	Decoration currDeco = getFullDecoration(0);
	p = buf;
	drawTextLen_for_tabpanel(tplmode, p, (int)STRLEN(p), currDeco, tapa);

	//fill the tailing area of current row.
	if (*tapa->prow >= tapa->offsetrow && *tapa->prow < tapa->offsetrow + tapa->maxrow) {
		fillRowsWithTwoCharsWithTailingArea(
			tplmode, *tapa->prow - tapa->offsetrow, *tapa->prow + 1 - tapa->offsetrow,
			*tapa->pcol, tapa->col_end, currDeco
		);
	}
	*tapa->pcol = tapa->col_end;
}

private S
startsWithPercentAndBang(Tabpanel* tapa) {
	if (!p_tpl)
		return NULL;

	S usefmt = p_tpl;
	int anyEmsgG_before = anyEmsgG;

	//When the format starts with "%!" then evaluate it as an expression and
	//use the result as the actual format string.
	if (usefmt[0] == '%' && usefmt[1] == '!') {
		Var tv = {};
		tv.tag = VAR_NUMBER;
		tv.number = tapa->currPort->id;
		set_var(tConst("g:tabpanel_winid"), &tv, false);

		S p = eval_to_string_safe(usefmt + 2, false);
		if (p)
			usefmt = p;

		unletImpl(u8"g:tabpanel_winid", true);

		if (anyEmsgG > anyEmsgG_before) {
			usefmt = NULL;
			optChangeStringOptionDirect(u8"tab.panel", u8"", opt_scope, SID_ERROR);
		}
	}

	return usefmt;
}

//do something by tplmode for drawing tabpanel.
private void
do_by_tplmode(
	Unt tplmode,
	Unt col_start,
	Unt col_end,
	OUT Unt* pcurtab_row,
	OUT Unt* tabNr
){
	Decoration fillerDeco = getFullDecoration(HILITE_TabpanelFill);
	Unt col = col_start;
	Unt row = 0;
	Var v;
	Tabpanel tapa;
	tapa.maxrow = commlineRowG;
	tapa.offsetrow = 0;
	tapa.col_start = col_start;
	tapa.col_end = col_end;

	if (tplmode != TPLMODE_GET_CURTAB_ROW && tapa.maxrow > 0) {
		while (tapa.offsetrow + tapa.maxrow <= *pcurtab_row)
			tapa.offsetrow += tapa.maxrow;
	}

	Tab* t = firstTabG;

	for (row = 0; t; row++) {
		if (tplmode != TPLMODE_GET_CURTAB_ROW && tapa.maxrow <= row - tapa.offsetrow)
			break;

		col = col_start;

		v.tag = VAR_NUMBER;
		v.number = indexOfTab(t);
		set_var(tConst("g:actual_curtabpage"), &v, true);

		if (t->topframe == topframeG) {
			if (tplmode == TPLMODE_GET_CURTAB_ROW) {
				*pcurtab_row = row;
				break;
			}
		}

		if (t == curtab) {
			tapa.currPort = curPor;
			tapa.po = firstPor;
		} else {
			tapa.currPort = t->curPor;
			tapa.po = t->firstPor;
		}

		S usefmt = startsWithPercentAndBang(&tapa);
		if (usefmt) {
			Byte buf[IOSIZE];
			S p = usefmt;
			Unt i = 0;

			while (p[i] != ZERO) {
				while (p[i] == '\n' || p[i] == '\r') {
					//fill the tailing area of current row.
					if (row >= tapa.offsetrow && row < tapa.offsetrow + tapa.maxrow) {
						fillRowsWithTwoCharsWithTailingArea(
						   tplmode,
						   row - tapa.offsetrow,
						   row - tapa.offsetrow + 1,
						   col, tapa.col_end, getFullDecoration(0)
						);
					}

					row++;
					col = col_start;
					p++;
				}

				while (p[i] != '\n' && p[i] != '\r' && p[i] != ZERO) {
					if (i + 1 >= sizeof(buf))
						break;
					buf[i] = p[i];
					i++;
				}
				buf[i] = ZERO;

				tapa.user_defined = buf;
				tapa.prow = &row;
				tapa.pcol = &col;
				drawTabpanelUserdefined(tplmode, &tapa);
				//p_tpl could have been freed in bookRenderStatusLine()
				if (!p_tpl) {
					usefmt = NULL;
					break;
				}

				p += i;
				i = 0;
			}
			if (usefmt != p_tpl)
				EE_CLEAR(usefmt);
		} else {
			tapa.user_defined = NULL;
			tapa.prow = &row;
			tapa.pcol = &col;
			draw_tabpanel_default(tplmode, &tapa);
		}

		unletImpl(u8"g:actual_curtabpage", true);

		t = t->next;

		if ((tplmode == TPLMODE_GET_TAB_NR)
				&& row >= tapa.offsetrow && (mouseRowG <= ((int)row - (int)tapa.offsetrow))
		) {
			*tabNr = v.number;
			break;
		}
	}

	//fill the area of TabPanelFill.
	fillRowsWithTwoCharsWithTailingArea(
		tplmode, row - tapa.offsetrow, tapa.maxrow, tapa.col_start, tapa.col_end, fillerDeco
	);
}

//}}}
