//EEGL - the Extensible development Environment for GNU/Linux
//Licensed under GPLv3, see the LICENSE file (c) Egor Sozonov

//## ui.c: terminal-based user interface for Eegl

//Terminal portal support, see ";help ;terminal".
//
//There are two parts:
//1. Generic code for all systems. It's the vterm for the terminal emulator.
//3. The Unix-like implementation. Uses pseudo-tty's (pty's).
//
//For each terminal one VTerm is constructed.
//this file.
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
#include "h/diff.h"
#include "h/eval.h"
#include "h/fileio.h"
#include "h/haul.h"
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


#include <assert.h>  //for assert()
#include <ctype.h> //for isdigit()
#include <errno.h> //for errno
#include <libintl.h> //for gettext()
#include <sys/file.h> //for FileStat, O_RDWR
#include <sys/ioctl.h> //for ioctl, winsize
#include <string.h> //for memset(), memcmp(), strcmp(), strlen()
#include <stdarg.h>
#include <time.h> //for timespec_get()
#include <libintl.h> //for gettext()
#include <termcap.h>
#include <termios.h> //for tcgetattr
#include <wchar.h>   //for WCWIDTH_FUNCTION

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

typedef struct {
	Short row;
	Short col;
} VTermPos;

//Specifies a rectangular screen area.
typedef struct {
	Short startRow;
	Short endRow;
	Short startCol;
	Short endCol;
} VRect;

typedef struct {
	S str;
	Unt len : 30;
	unsigned int initial : 1;
	unsigned int final : 1;
} VTermStringFragment;

typedef struct {
	Short rows, cols;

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

typedef enum {
	VTERM_DAMAGE_CELL,    // every cell
	VTERM_DAMAGE_ROW,     // entire rows
	VTERM_DAMAGE_SCREEN,  // entire screen
	VTERM_DAMAGE_SCROLL,  // entire screen + scrollrect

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

//Copies of VState fields that the 'resize' callback might have reason to edit. 'resize'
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

typedef Boole (*WaitFn)(Long wtime, OUT Boole* interrupted, Boole ignore_input);

STRUCT(VState);
STRUCT(VScreen);
STRUCT(VTerm);

typedef struct {
	int (*sb_popline)(int cols, Arr(ScreenCell) cells, Terminal* user);
	int (*sb_clear)(Terminal* user);
} VTermScreenCallbacks;

//Information returned by get_tty_info().
typedef struct {
	int backspace;   //what the Backspace key produces
	int enter;      //what the Enter key produces
	int interrupt;   //interrupt character
	int nl_does_cr;   //true when a NL is expanded to CR-NL on output
} TtyInfo;

typedef struct {
	int topEnd;
	int midStart;
	int midEnd;
	int botStart; //first row of the bot area that needs updating. 999 when no bot area updating
	LineNr modTop;
	LineNr modBot;
	LineNr oldBottLine;
	Boole eof;
	Boole topToMod; //redraw above modTop
} UpdatePortalInfo;

typedef struct {
	int start; //start row. first row in the portal to be drawn
	int end;
} Inter;

typedef struct {
	Inter portal;
	Long virtualCol; //virtual column, before wrapping
	int portalRow;	 //row in the portal, excl windowRow
	PosNoVirt screenAfterWrapping;//visual row, column on the screen, incl windowRow, after
											//wrapping
	int virtualOffset; //offset for virtual text
	Inter invert;      //color inversion decoration
	Unt t;          //target ind in glif/deco where we insert characters
} DrawLoc;

//structure with variables passed between drawLineOnScreen() and other functions
typedef struct {
	Byte state;   //what to draw next. DRAWING_* constants in this file
	DrawLoc l;

	LineNr lnumToDraw;      //line number to be drawn

	Boole eol_hl_off; //if hilited char is after EOL
	S ptr;            //current position in text line
	S line;           //current text line start

	Decoration portalDeco;  //background for the whole portal, except margins and "~" lines.
	Decoration cursorlineDeco; //set when @cursorline active
	Decoration lineDeco;   //for the whole line, includes @cursorline
	Unt flushFlags;   //flags for flushLine()

	int textPropAbove_count;

	Decoration charDeco; //decorations for the next character

	Decoration extraDeco; //decorations for extraBytes, should be combined with portalDeco if
						       //needed
	Unt extraChar;   //extra char, virtual text
	Unt finalChar;   //final char, mandatory if set
	Text extraBytes;      //virtual text. This is only used when extraChar and finalChar are ZERO
	Boole textPropHasExtra; //extraBytes.len set for textprop
	Boole start_extra_for_textprop; //textPropHasExtra was just set

	Boole textPropHasExtraSaved;
	Decoration saved_charDeco;

	Byte extra[4 + MB_MAXBYTES]; //relative line num must fit in here, as well any text sign
	Text savedExtra; //saved "extra" items for when state becomes DRAWING_TEXT (again)

	HiliteId diffHiId;      //type of diff hiliting
	int fillerLines;  //nr of filler lines to be drawn
	int fillerTodo;   //nr of filler lines still to do + 1
	SignHilite signHilites;
	//do consider wrapping in linebreak mode only after encountering a non whitespace char
	Boole needLinebreak;
	Unt textPropNext;  //next text property to use
	Boole syntaxHilitingOn;
	int* anyEmsgSave;
	int cellsToSkip;   //nr of cells to skip for leftCol or skipCol
	Long bufferLen;    //length of the currently built part of the text line
	int changeIndex;
	HiliteId searchHiId;
	Boole didLine;
	Boole inMultispace;//in multiple consecutive spaces
	int multispacePos; //position in lcs-multispace string
} DrawCtx;

typedef struct {
	Decoration lineDecoSaved;
	Boole signPresent;
	LineNr lnum;
	Boole inCurLine;
	Unt lastTextpropTextInd;
	Boole isLineVisible;
	int drawingOnlyNumberCol;
	int left_curline_col;
	int right_curline_col;
	Boole areaHiliting;
	Boole hasExtraHiliting;
	Arr(TextProp) textProps;
	Arr(int) textPropIndices;
	Unt textPropCount;
	int invertColPrev; //start of inverting after cursor
	Decoration visualDeco;
	Boole noInvertCursor;
	DiffLine* lineChanges;
	int* changeStart;
	int* changeEnd;
	int currCheckedCol;
	int vcolFirstChar;
	ColNr trailcol;   //start of trailing spaces
	ColNr leadcol;      //start of leading spaces
} Subcontext;

typedef struct {
	Boole decoPriority;
	Unt multiByte;
	Boole mb_utf8;
	Arr(Unt) characterCombiner; //len = MAX_COMBINED_SYMBOLS

	Unt listCharEndOfLine;
	Decoration areaDeco;
	Decoration g;
	Boole textPropFlags;
	int numDecoCells;
	Boole textPropAbove;
	int didLineDeco;
	Boole resetOverlayDeco;
	Long prevVirtualCol;
	Decoration multiDeco;

	int skippedCells;  //nr of skipped cells for virtual text to be added to m.l.virtualCol later
} SubSubcontext;

//2 for the relative line number, another one for padding (also reused for signs)
pub
#define COL_PROLOGUE_WIDTH 3

//Parsed single names like the hilite group name or "clear"
typedef struct {
	Short start;
	Short end;
} HiKey;

//Parsed key-value pairs like "fg=blue"
typedef struct {
	Short start;
	Short keyEnd; //position of the "=". The value starts at (keyEnd + 1)
	Short end;
} HiKeyValue;

//Information about a hilite group. The ID of a hilite group is also called group ID.
//This is module-private info, the publically usable part is written to decorationsG.

typedef struct {
	HiliteId hiId;
	Text name;
	VTermDeco flags;   //flag of text decoration combo (bold, underline etc)
	Byte fieldPresence; //HI_HAS_* and HI_IS_LINK flags
	VTermColor fg; //foreground color
	VTermColor bg; //background color
	VTermColor under; //underline color, if underline is applied

	Short link;   //link to this hilite group ID
	ScriptPos deflink_sctx; //script where the default link was set
	ScriptPos script_ctx;   //script in which the group was last set
} HiliteGroup;


//All possible keys, used for parsing
typedef enum {
	BG,
	FG,
	UNDER,
	DECO,
	LINK,
	KEY_PARSE_ERROR
} HiliteKey;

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



//Output to the screen (console, terminal emulator) is minimized
//by remembering what is already on the screen, and only updating the parts that changed.
//Thus there are the main Draw: mP, and the staging Draw: stagingP.
//
//glif[off]  Contains a copy of the whole screen as it is currently displayed
//                  (excluding text written by external commands).
//
//decoP[off]     The associated (drawn) decorations.
//columnP[off]   The virtual columns in the line. -1 means not available or before buffer text.
//
//
//Multi-byte characters are converted to Unicode and stored in composed[].
//glif[] contains the first byte only. For an ASCII character without composing chars
//composedP[] will be 0 and composingP[][] is not used.
//When the character occupies two display cells, the next byte in glif[] is 0.
//composingP[][] contain up to 'maxcombine' composing characters (drawn on top of the first
//character). There is 0 after the last one used.
//Dimensions of all arrays in the main Draw: visibleRowsG x visibleColumnsG
//Dimensions of all arrays in the staging Draw: 1 x visibleColumnsG
typedef struct {
   S glif;
   Arr(Unt) composing;//for composing characters. Blocks of MAX_COMBINED_SYMBOLS nums
	Arr(Unt) composed;
	Arr(ColNr) column;//virtual columns for each line
	Arr(Unt) lineStart;  //offset from glif[] for the start of line 'n'. That value is used
	                     //for composingP[], decoP[] and columnP[].
	                     //Note: before the screen is initialized, these can be null.
	Arr(Decoration) deco;
	Arr(Boole) wrap;     //line wraps to next line
} Draw;


//"lineStart[n]" is the offset from glif[] for the start of text line 'n' (not the displayed
//line). That value is used for composingP[], decoP[] and columnP[]. Note: before the screen
//is initialized, these can be null.

#define TPLMODE_GET_CURTAB_ROW 0 //set pcurtab_row. don't redraw tabpanel.
#define TPLMODE_GET_TAB_NR     1 //set ptabNr. don't redraw tabpanel.
#define TPLMODE_REDRAW         2 //redraw tabpanel.

#define TPL_FILLCHAR      ' '


//Flags for drawUpdateScreen(). The higher the value, the higher the priority.
pub
#define UPD_VALID_NO_UPDATE 5  //no new changes, keep the command line if possible
#define UPD_VALID          10  //book not changed, or changes marked with b_mod_*
#define UPD_INVERTED       20  //redisplay inverted part that changed
#define UPD_INVERTED_ALL   25  //redisplay whole inverted part
#define UPD_REDRAW_TOP     30  //display first w_upd_rows screen lines
#define UPD_SOME_VALID     35  //like UPD_NOT_VALID but may scroll
#define UPD_NOT_VALID      40  //book needs complete redraw
#define UPD_CLEAR          50  //screen messed up, clear it



pub
#define HI_HAS_FG     1
#define HI_HAS_BG     2
#define HI_HAS_DECO   4
#define HI_IS_LINK    8
#define HI_HAS_UNDER 16

pub
#define EMPTY_DECO  (Decoration){.hiId = HILITE_NULL, .fieldPresence = 0, .flags = 0}

//{{{hilite groups

//Table with the specifications for an decoration number. Note that this table is used by ALL
//books. This is required because the TUI can redraw at any time for any book.
private HiliteGroup hilites[] = {

#define HI(na, presence, fgA, bgA, decoFlags, lnk) (HiliteGroup){\
	.name = tConst(#na), .fg = fgA, .bg = bgA, .flags = decoFlags, .fieldPresence = presence,\
	.link = lnk},

//The hilite groups
pubWrap("enum HiliteId : unsigned char {\n#define HI(a, b, c, d, e, f) HILITE_##a,\n",
	"HILITE_NULL\n#undef HI\n};\n"
)
HI(None, HI_HAS_FG|HI_HAS_BG, 7, 0, 0, 0)
HI(NonText, HI_HAS_FG, 4, 0, DECO_BOLD, 0)
HI(NormalFloat, HI_IS_LINK, 0, 0, 0, HILITE_None)
HI(Directories, HI_IS_LINK, 0, 0, 0, HILITE_None)        //directories in CTRL-D listing
HI(ErrorMsg, HI_HAS_FG|HI_HAS_BG, 7, 1, 0, 0)
HI(WarningMsg, HI_HAS_FG|HI_HAS_BG, 9, 7 + 232, 0, 0)    //warning messages
HI(MoreMsg, HI_IS_LINK, 0, 0, 0, HILITE_None)            //"--More--" message
HI(ModeName, HI_HAS_DECO, 0, 0, DECO_BOLD, 0)            //Mode (e.g., "-- INSERT --")
HI(CurrentLineNr, HI_IS_LINK, 0, 0, 0, HILITE_None)      //current line number
HI(CurrentSign, HI_IS_LINK, 0, 0, 0, HILITE_None)        //current line sign column
HI(CurrentFold, HI_IS_LINK, 0, 0, 0, HILITE_None)        //current line fold
HI(YesNoQuestions, HI_IS_LINK, 0, 0, 0, HILITE_None)     //return to continue message
						                                      //and yes/no questions
HI(StatusLine, HI_HAS_DECO, 0, 0, DECO_INVERSE, 0)       //status lines
HI(StatusLinesInactive, HI_HAS_DECO, 0, 0, DECO_INVERSE, 0) //status line of non-current portal
HI(VertSplit, HI_HAS_DECO, 0, 0, DECO_INVERSE, 0) //column to separate vertically split portals
HI(OutputOfAutocmd, HI_IS_LINK, 0, 0, 0, HILITE_None)    //Titles for output from
						                                      //";set all", ";autocmd" etc
HI(VisualMode, HI_HAS_DECO, 0, 0, DECO_BOLD, 0)          //Visual mode
HI(WildcardMenu, HI_IS_LINK, 0, 0, 0, HILITE_None)       //Wildmenu hilite
HI(FoldedLine, HI_IS_LINK, 0, 0, 0, HILITE_None)         //Folded line
HI(DiffTextAdd, HI_HAS_FG, 2, 0, 0, 0)                   //Added diff line
HI(DiffText, HI_HAS_FG, 4, 0, 0, 0)                      //Changed diff line
HI(DiffChangedTextInChanged, HI_IS_LINK, 0, 0, 0, HILITE_None) //Text Changed in changed diff
HI(DiffAddedTextInChanged, HI_IS_LINK, 0, 0, 0, HILITE_None) //Text Added in changed diff line
HI(DiffDeleted, HI_HAS_FG|HI_HAS_BG|HI_HAS_DECO, 4, 14, DECO_BOLD, 0) //HILITE_DiffDeleted
HI(SignColumn, HI_HAS_FG|HI_HAS_BG, 6, 232 + 10, 0, 0)   //Sign column
HI(Pmenu, HI_HAS_FG|HI_HAS_BG, 0, 4, 0, 0)               //popup menu normal item
HI(PmenuSelected, HI_HAS_BG, 0, 4 + 232, 0, 0)           //popup menu selected item
HI(PmenuMatchedText, HI_IS_LINK, 0, 0, 0, HILITE_None)   //popup menu matched text in normal item
HI(PmenuMatchedInSelected, HI_IS_LINK, 0, 0, 0, HILITE_None) //popup menu matched text in
						                                          //selected item
HI(PmenuNormalItem, HI_IS_LINK, 0, 0, 0, HILITE_None)    //popup menu normal item "kind"
HI(PmenuSelectedItem, HI_IS_LINK, 0, 0, 0, HILITE_None)  //popup menu selected item "kind"
HI(PmenuExtraText, HI_IS_LINK, 0, 0, 0, HILITE_None)     //popup menu normal item "menu"
						                                      //(extra text)
HI(PmenuSelectedExtraText, HI_IS_LINK, 0, 0, 0, HILITE_None)//popup menu selected item "menu"
																				//(extra text)
HI(PmenuScrollbar, HI_HAS_BG, 0, 12 + 232, 0, 0)         //popup menu scrollbar
HI(PmenuScrollBarThumb, HI_HAS_BG, 0, 7, 0, 0) //40 popup menu scrollbar thumb
HI(Tabpanel, HI_HAS_BG, 0, 4, 0, 0)                      //tabpanel
HI(TabpanelSelected, HI_IS_LINK, 0, 0, 0, HILITE_None)   //tabpanel selected
HI(TabpanelFill, HI_IS_LINK, 0, 0, 0, HILITE_None)       //tabpanel filler
HI(CursorLine, HI_HAS_BG, 0, 8 + 232, 0, 0)              //@cursorline
HI(LocationPortalSelected, HI_IS_LINK, 0, 0, 0, HILITE_PmenuSelectedItem) //location portal line
						                                                       //currently selected
HI(TerminalStatusLine, HI_IS_LINK, 0, 0, 0, HILITE_None)  //status lines of terminal portals
HI(TerminalNoncurrentStatusLine, HI_IS_LINK, 0, 0, 0, HILITE_None)//status lines of
																						//not-current terminal
																						//portals
HI(TerminalRed, HI_HAS_FG, 1, 0, 0, 0)       //status lines of not-current terminal portals
HI(TerminalGreen, HI_HAS_FG, 10, 0, 0, 0)    //status lines of not-current terminal portals
HI(TerminalBlue, HI_HAS_FG, 4, 0, 0, 0)      //status lines of not-current terminal portals
HI(MessageArea, HI_IS_LINK, 0, 0, 0, HILITE_None)        //message area
HI(MetaSpecialKeys, HI_IS_LINK, 0, 0, 0, HILITE_None)    //Meta & special keys listed with
						                                      //";map", text that is
						                                      //displayed different
HI(LineNr, HI_HAS_FG, 3, 0, 0, 0)              //line number for ";number" and ";#" commands
HI(LineNrAbove, HI_IS_LINK, 0, 0, 0, HILITE_LineNr)
HI(LineNrBelow, HI_IS_LINK, 0, 0, 0, HILITE_LineNr)
HI(Directory, HI_HAS_FG, 14, 0, 0, 0)
HI(CursorLineNr, HI_HAS_FG|HI_HAS_DECO, 3, 0, DECO_BOLD, 0)
HI(Question, HI_HAS_FG|HI_HAS_DECO, 10, 0, DECO_BOLD, 0)
HI(SpecialKey, HI_HAS_FG, 12, 0, 0, 0)
HI(Title, HI_HAS_FG|HI_HAS_DECO, 13, 0, DECO_BOLD, 0)
HI(InfoMsg, HI_HAS_FG|HI_HAS_BG, 10, 6 + 232, 0, 0)
HI(ComplMatchIns, HI_HAS_DECO, 0, 0, DECO_INVERSE, 0)
HI(WildMenu, HI_HAS_FG|HI_HAS_BG, 0, 3, 0, 0)
HI(Folded, HI_HAS_FG|HI_HAS_BG, 14, 2 + 232, 0, 0)
HI(Visual, HI_HAS_FG|HI_HAS_BG, 23 + 232, 16 + 232, 0, 0)
HI(ColorColumn, HI_HAS_BG, 0, 1, 0, 0)
HI(MatchParen, HI_HAS_FG, 6, 0, 0, 0)
HI(StatusLineTerm, HI_HAS_FG|HI_HAS_BG|HI_HAS_DECO, 2, 10, DECO_BOLD, 0)
HI(StatusLineTermNC, HI_HAS_FG|HI_HAS_BG, 5, 3, 0, 0)
HI(Search, HI_HAS_FG|HI_HAS_BG, 0, 11, 0, 0)
HI(CurSearch, HI_IS_LINK, 0, 0, 0, HILITE_Search)
HI(LocationLine, HI_IS_LINK, 0, 0, 0, HILITE_Search)
HI(LocationFileName, HI_IS_LINK, 0, 0, 0, HILITE_None)
HI(LocationSeparator, HI_IS_LINK, 0, 0, 0, HILITE_None)
HI(Comment, HI_HAS_FG, 2, 0, 0, 0)
HI(Constant, HI_HAS_FG, 44, 0, 0, 0)
HI(Special, HI_HAS_FG, 54, 0, 0, 0)
HI(Identifier, HI_HAS_FG, 55, 0, 0, 0)
HI(Statement, HI_HAS_FG, 52, 0, 0, 0)
HI(PreProc, HI_HAS_FG, 25, 0, 0, 0)
HI(Type, HI_HAS_FG, 35, 0, 0, 0)
HI(Keyword, HI_HAS_FG, 155, 0, 0, 0)
HI(Ignore, HI_HAS_FG, 7 + 232, 0, 0, 0)
HI(Added, HI_HAS_FG, 252, 0, 0, 0)
HI(Changed, HI_HAS_FG, 225, 0, 0, 0)
HI(Removed, HI_HAS_FG, 1, 0, 0, 0)
HI(Error, HI_HAS_BG, 0, 1, 0, 0)
HI(Todo, HI_HAS_FG|HI_HAS_BG, 4, 3, 0, 0)
HI(Bold, HI_HAS_DECO, 0, 0, DECO_BOLD, 0)
HI(Italic, HI_HAS_DECO, 0, 0, DECO_ITALIC, 0)

#undef HI
};

//}}}
//}}}
//{{{vTerm (abstraction over a terminal)
//{{{includes
//{{{utilities

#define STRFrect "(%d,%d-%d,%d)"
#define ARGSrect(r) (r).startRow, (r).startCol, (r).endRow, (r).endCol


//Expand dst to contain src as well
private void
rect_expand(VRect *dst, VRect *src) {
	if (dst->startRow > src->startRow) dst->startRow = src->startRow;
	if (dst->startCol > src->startCol) dst->startCol = src->startCol;
	if (dst->endRow   < src->endRow)   dst->endRow   = src->endRow;
	if (dst->endCol   < src->endCol)   dst->endCol   = src->endCol;
}

//Clip the dst to ensure it does not step outside of bounds
private void
rect_clip(VRect *dst, VRect *bounds) {
	if (dst->startRow < bounds->startRow) dst->startRow = bounds->startRow;
	if (dst->startCol < bounds->startCol) dst->startCol = bounds->startCol;
	if (dst->endRow   > bounds->endRow)   dst->endRow   = bounds->endRow;
	if (dst->endCol   > bounds->endCol)   dst->endCol   = bounds->endCol;
	//Ensure it doesn't end up negatively-sized
	if (dst->endRow < dst->startRow) dst->endRow = dst->startRow;
	if (dst->endCol < dst->startCol) dst->endCol = dst->startCol;
}

//True if the two rectangles are equal
private int rect_equal(VRect *a, VRect *b) {
  return (a->startRow == b->startRow)
	&& (a->startCol == b->startCol)
	&& (a->endRow   == b->endRow)
	&& (a->endCol   == b->endCol);
}

//True if small is contained entirely within big
private int
rect_contains(VRect *big, VRect *small) {
  if (small->startRow < big->startRow) return 0;
  if (small->startCol < big->startCol) return 0;
  if (small->endRow   > big->endRow)   return 0;
  if (small->endCol   > big->endCol)   return 0;
  return 1;
}

//True if the rectangles overlap at all
private int
rect_intersects(VRect* a, VRect* b) {
	if (a->startRow > b->endRow || b->startRow > a->endRow)
		return 0;
	if (a->startCol > b->endCol || b->startCol > a->endCol)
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

typedef void VTermOutputCallback(S s, Unt len, void *user);

STRUCT(VTermGlyphInfo);

struct VTermLineInfo {
	Unt doublewidth:1;  //DECDWL or DECDHL line
	Unt doubleheight:2; //DECDHL line (1=top 2=bottom)
	Unt continuation:1; //Line is a flow continuation of the previous
};

typedef struct {
	int (*moverect)(VRect dest, VRect src, VScreen* user);
	int (*initpen)(VScreen* user);
} VTermStateCallbacks;

struct VTerm {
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

		Unt in_esc : 1;

		int intermedlen;
		Byte intermed[INTERMED_MAX];

		union {
			struct {
			int leaderlen;
			Byte leader[CSI_LEADER_MAX];

			int argi;
			Long args[CSI_ARGS_MAX];
			} csi;
			struct {
				int command;
			} osc;
			struct {
				int commandlen;
				Byte command[CSI_LEADER_MAX];
			} dcs;
		} v;

		VState* cbdata;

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

	VState* state;
	VScreen* screen;

	int in_backspace;
};

typedef struct {
	int (*control)(Byte control, VState* user);
	int (*dcs)(S command, Unt commandlen, VTermStringFragment frag, void *user);
	int (*apc)(VTermStringFragment frag, VState* user);
	int (*pm)(VTermStringFragment frag, VState* user);
	int (*sos)(VTermStringFragment frag, VState* user);
} VTermStateFallbacks;

typedef enum {
	VTERM_SELECTION_CLIPBOARD = (1<<0),
	VTERM_SELECTION_PRIMARY   = (1<<1),
	VTERM_SELECTION_SECONDARY = (1<<2),
	VTERM_SELECTION_SELECT    = (1<<3),
	VTERM_SELECTION_CUT0      = (1<<4), //also CUT1 .. CUT7 by bitshifting
} VTermSelectionMask;

struct VState {
	VTerm* vt;

	VScreen* screen;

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
		Unt keypad:1;
		Unt cursor:1;
		Unt autowrap:1;
		Unt insert:1;
		Unt newline:1;
		Unt cursor_visible:1;
		Unt cursor_blink:1;
		Unt cursor_shape:2;
		Unt alt_screen:1;
		Unt origin:1;
		Unt screen:1;
		Unt leftrightmargin:1;
		Unt bracketpaste:1;
		Unt report_focus:1;
		Unt modify_other_keys:1;
		Unt kitty_keyboard:1;
	} mode;

	int gl_set, gr_set, gsingle_set;

	CellDeco pen;

	VTermColor defaultFg;
	VTermColor defaultBg;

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
		Unt recvpartial;
		Unt sendpartial;
	} selection;
  } tmp;

	struct {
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

private Unt
utf8_seqlen(Long codepoint) {
  if (codepoint < 0x0000080) return 1;
  if (codepoint < 0x0000800) return 2;
  if (codepoint < 0x0010000) return 3;
  if (codepoint < 0x0200000) return 4;
  if (codepoint < 0x4000000) return 5;
  return 6;
}

//Does NOT ZERO-terminate the buffer
private int
fill_utf8(Long codepoint, S str) {
	Unt nbytes = utf8_seqlen(codepoint);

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
private void rect_expand(VRect *dst, VRect *src);
private void rect_clip(VRect *dst, VRect *bounds);
private int rect_equal(VRect *a, VRect *b);
private int rect_contains(VRect *big, VRect *small);
private int rect_intersects(VRect* a, VRect* b);
private Unt utf8_seqlen(Long codepoint);
private int fill_utf8(Long codepoint, S str);
private int vterm_is_modify_other_keys(VTerm *vt);
private int vterm_is_kitty_keyboard(VTerm *vt);
private void vterm_keyboard_unichar(VTerm* vt, Unt c, VTermModifier mod);
private void vterm_keyboard_key(VTerm *vt, VTermKey key, VTermModifier mod);
private void vterm_keyboard_start_paste(VTerm *vt);
private void vterm_keyboard_end_paste(VTerm *vt);
private void * vMalloc(Unt size);
private VTerm * vterm_build(VTermBuilder* builder);
private VTerm * vterm_new_with_allocator(int rows, int cols);
private void vterm_free(VTerm *vt);
private void vterm_get_size(const VTerm *vt, Unt *rowsp, Unt *colsp);
private void vterm_set_size(VTerm* vt, int rows, int cols);
private void vterm_push_output_bytes(VTerm* vt, Arr(Byte) bytes, Unt len);
private void vterm_push_output_vsprintf(VTerm *vt, const char* format, va_list args);
private void vterm_push_output_sprintf(VTerm *vt, const char *format, ...);
private void vterm_push_output_sprintf_ctrl(VTerm *vt, unsigned char ctrl, const char *fmt, ...);
private void vterm_push_output_sprintf_str(VTerm* vt, unsigned char ctrl, int term, const char *fmt, ...);
private Unt vterm_output_get_buffer_current(const VTerm *vt);
private Unt vterm_output_read(VTerm *vt, S builder, Unt len);
private void vterm_scroll_rect(
		VRect rect,
		int downward,
		int rightward,
		int (*moverect)(VRect src, VRect dest, VScreen* user),
		int (*eraserect)(VRect rect, VScreen* user),
		VScreen* user
);
private int bisearch(Unt ucs, Interval* table, int max);
private int vterm_unicode_is_ambiguous(Unt codepoint);
private int vterm_get_special_pty_type_placeholder(void);
private int vterm_unicode_width(Unt codepoint);
private int vterm_get_special_pty_type(void);
private void penSetpenattr(
		VState* state, VTermAttr attr,
#ifdef DEBUG
		VTermValueType type,
#endif
		VTermValue* val
);
private void setpenattr_int(VState* state, VTermAttr attr, int number);
private void setpenattr_col(VState* state, VTermAttr attr, VTermColor color);
private void set_pen_col_ansi(VState* state, VTermAttr attr, Long col);
private void stateSetDefaultColors( VState* state, VTermColor defaultFg, VTermColor defaultBg);
private void vterm_state_newpen(VState* state);
private void vterm_state_resetpen(VState* state);
private void vterm_state_savepen(VState *state, int save);
private void vterm_state_get_default_colors(
		VState* state, OUT VTermColor* defaultFg, OUT VTermColor* defaultBg
);
private void vterm_state_setpen(VState* state, Long args[], int argcount);
private int vterm_state_getpen_color(VTermColor col, int argi, Long args[], Boole isFg);
private int vterm_state_getpen(VState* state, Long args[], int);
private void output_mouse(VState *state, int code, int pressed, int modifiers, int col, int row);
private void vterm_mouse_move(VTerm *vt, int row, int col, VTermModifier mod);
private void vterm_mouse_button(VTerm *vt, int button, int pressed, VTermModifier mod);
private void screenClearCell(VScreen* screen, OUT ScreenCell* cell);
private ScreenCell * getcell(VScreen* screen, int row, int col);
private ScreenCell * alloc_buffer(VScreen* screen, int rows, int cols);
private void damagerect(VScreen* screen, VRect rect);
private void damagescreen(VScreen *screen);
private int putglyph(VTermGlyphInfo* info, VTermPos pos, VScreen* screen);
private void pushLineFromRow(VScreen* screen, int row);
private int moveRectImpl(VRect dest, VRect src, VScreen* screen);
private int moverect_user(VRect dest, VRect src, VScreen* screen);
private int eraseImpl(VRect rect, VScreen* screen);
private int erase_user(VRect rect, VScreen* screen);
private void vterm_rect_move(VRect *rect, int row_delta, int col_delta);
private int erase(VRect rect, VScreen* user);
private int scrollrect(VRect rect, int downward, int rightward, VScreen* screen);
private int movecursor(VTermPos pos, VTermPos oldpos, int visible, VScreen* screen);
private int setpenattr(VTermAttr attr, VTermValue* val, VScreen* screen);
private int settermprop(VTermProp prop, VTermValue* val, VScreen* screen);
private int line_popcount(ScreenCell* buffer, int row, int, int cols);
private void resize_buffer(
	VScreen* screen, int bufidx, int newRows, int newCols, int active,
	VTermStateFields* statefields
);
private int resize(Short newRows, Short newCols, VTermStateFields* fields, VScreen* screen);
private int setlineinfo(Short row, VTermLineInfo* newinfo, VTermLineInfo* oldinfo, VScreen* screen);
private Boole sb_clear(VScreen* screen);
private VScreen * screen_new(VTerm* vt);
private void vterm_screen_free(VScreen* screen);
private void vterm_screen_reset(VScreen *screen);
private Unt insertCharsIntoBuf(VScreen* screen, OUT void* buffer, Unt len, VRect rect);
private Unt vterm_screen_get_text(VScreen* screen, S str, Unt len, VRect rect);
private int getScreenCell(VScreen* screen, VTermPos pos, OUT ScreenCell* cell);
private VScreen * vterm_obtain_screen(VTerm *vt);
private void vterm_screen_enable_altscreen(VScreen *screen, int altscreen);
private void vterm_screen_flush_damage(VScreen *screen);
private int is_intermed(unsigned char c);
private void do_control(VTerm* vt, Byte control);
private void do_csi(VTerm *vt, char command);
private void do_escape(VTerm* vt, Byte command);
private void string_fragment(VTerm* vt, S str, Unt len, int final);
private Unt vterm_input_write(VTerm* vt, S bytes, Unt len);
private void statePutglyph(VState* state, Unt chars[], int width, VTermPos pos);
private void updatecursor(VState* state, VTermPos* oldpos, Boole cancel_phantom);
private void stateErase(VState* state, VRect rect);
private VState* vterm_state_new(VTerm* vt);
private void vterm_state_free(VState* state);
private void scroll(VState* state, VRect rect, int downward, int rightward);
private void linefeed(VState* state);
private void grow_combine_buffer(VState* state);
private void set_col_tabstop(VState *state, int col);
private void clear_col_tabstop(VState* state, int col);
private int is_col_tabstop(VState* state, int col);
private int is_cursor_in_scrollregion(VState* state);
private void tab(VState* state, int count, int direction);
private void set_lineinfo(VState* state, int row, Boole force);
private int on_text(S, Unt, VState* state);
private int on_control(Byte control, VState* state);
private int settermprop_bool(VState* state, VTermProp prop, Boole v);
private int settermprop_int(VState* state, VTermProp prop, int v);
private int settermprop_string(VState* state, VTermProp prop, VTermStringFragment frag);
private void savecursor(VState* state, int save);
private int on_escape(Arr(Byte) bytes, Unt len, VState* state);
private void set_mode(VState* state, int num, int val);
private void request_dec_mode(VState* state, int num);
private int on_csi(
	S leader,
	Long args[],
	int argcount,
	S intermed,
	Byte command,
	VState* state
);
private void osc_selection(VState* state, VTermStringFragment frag);
private int on_osc(int command, VTermStringFragment frag, VState* state);
private void request_status_string(VState* state, VTermStringFragment frag);
private int on_dcs(S command, Unt commandlen, VTermStringFragment frag, VState* state);
private int on_apc(VTermStringFragment frag, VState* state);
private int on_pm(VTermStringFragment frag, VState* state);
private int on_sos(VTermStringFragment frag, VState* state);
private Boole on_resize(Short rows, Short cols, VState* state);
private VState * vterm_obtain_state(VTerm* vt);
private void vterm_state_reset(VState* state, Boole hard);
private void vterm_state_get_cursorpos(VState* state, VTermPos* cursorpos);
private void vterm_state_get_mousestate(VState* state, VTermMouseState* mousestate);
private void vterm_state_set_callbacks(VState* state, VScreen* user);
private int vterm_state_set_termprop(VState* state, VTermProp prop, VTermValue* val);
private void vterm_state_focus_in(VState *state);
private void vterm_state_focus_out(VState *state);
private int cursor_color_equal(S lhs_color, S rhs_color);
private void cursor_color_copy(OUT S* to_color, S from_color);
private S get_terminaloname(Expand*, int idx);
private S get_termkill_name(Expand*, int idx);
private ChannelFdKind get_tty_part(Terminal* term);
private void position_cursor(Portal *po, VTermPos* pos);
private void update_cursor(Terminal* term, int redraw);
private int sendMouse(VTerm *vterm, int button, int pressed);
private int handleMouseEvent(VTerm *vterm, Unt key);
private void add_scrollback_line_to_buffer(Terminal *term, S text, Unt len);
private int equal_celattr(CellDeco *a, CellDeco *b);
private int add_empty_scrollback(Terminal *term, CellDeco *fillDeco, int lnum);
private void cleanup_scrollback(Terminal *term);
private int forAllPortalsAndCurPort(OUT Portal **po, OUT int *did_curPor);
private void ui_cursor_shape_forced(Boole forced);
private void set_dirty_snapshot(Terminal* term);
private int handle_damage(VRect rect, Terminal* term);
private void term_scroll_up(Terminal* term, int startRow, int count);
private int handle_moverect(VRect dest, VRect src, Terminal* term);
private int handle_movecursor(VTermPos pos, VTermPos, Boole visible, Terminal* term);
private int handle_settermprop(VTermProp prop, VTermValue* value, Terminal* term);
private void handleShellResize(void);
private int handle_resize(int rows, int cols, void *user);
private int handle_pushline(int cols, Arr(ScreenCell) cells, Terminal* term);
private void handle_postponed_scrollback(Terminal *term);
private void handle_drop_command(ListItem* item);
private int is_permitted_term_api(S func, S pat);
private void handle_call_command(Terminal* term, Channel* channel, ListItem* item);
private Unt url_decode(const char *src, const Unt len, S dst);
private void sync_shell_dir(ArrayList* gap);
private int parse_osc(int command, VTermStringFragment frag, void *user);
private int parse_csi(
	S,
	Long args[],
	int argcount,
	S,
	Byte command,
	Terminal* term
);
private void * vterm_malloc(Unt size);
private int create_vterm(Terminal* term, int rows, int cols);
private void dump_term_color(FILE* fd, VTermColor color);
private void dump_is_corrupt(ArrayList* gap);
private void append_cell(ArrayList* gap, CellDeco* cell);
private void prepare_to_exit(void);
private void mch_write(S s, int len);
private int isEeglXterm(S name);
private void applyBuiltinCapability(Arr(TinfoEntry) entries, int len);
private void get_term_entries(OUT int* height, OUT int* width);
private S invoke_tgetent(S tbuf, S terminalName);
private S eeTgetstr(S s, Byte **pp);
private void getlinecol(Arr(Long) cols, Arr(Long) rows);
private int out_char_nf(Unt c);
private void termMoveCursor(int row, int col);
private void term_cursor_right(int i);
private void term_append_lines(int line_count);
private void term_delete_lines(int line_count);
private int can_get_termresponse(void);
private void requestSent(TermRequest* status);
private int termrequest_any_pending(void);
private void termApplyFgColor(Byte n);
private void termApplyBgColor(Byte n);
private void termApplyUnderColor(Byte n);
private void ttest(int pairs);
private void setWindowSizeInner(int width, int height, Boole mustset);
private void stopRawMode(void);
private void term_cursor_mode(int forced);
private void term_cursor_color(S color);
private int blink_state_is_inverted(void);
private void termSetCursorShape(int shape, int blink);
private void scroll_region_set(Portal* wp, int off);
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
	int trail,
	int csi_len,
	int offset,
	NULLABLE OUT Text buffer,
	int* bufLen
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
private int get_tty_info(int fd, TtyInfo* info);
private void mch_termSetMode(TermInputMode tmode);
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
private int windowResizer(int check_only);
private int mch_inchar(
	OUT S buf,
	int maxlen,
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
);
private int incharLoop(
	OUT S buf,
	int maxlen,
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt,
	WaitFn wait_func,
	int (*resizeFn)(int check_only)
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
private void setWindowSizeImpl(void);
private int fillRowsWithCharsWithColumnOffset(
	Portal* po,
	int c1,
	int c2,
	int off,
	int width,
	int row,
	int endrow,
	Decoration deco
);
private Decoration toScreenDeco(Unt hiId);
private void drawVoidAtPortalEnd(
	Portal* po,
	Unt c1,
	Unt c2,
	int draw_margin,
	int row,
	int endrow,
	Short hl
);
private Boole comp_char_differs(int offFrom, int offTo);
private Boole charNeedsRedraw(int from, int to, int cols);
private int blocked_by_popup(int row, int col);
private int skipForPopup(int row, int col);
private Unt fillchar_vsep(OUT Decoration* deco);
private void flushLine(PosNoVirt windowPos, int endcol, int clearWidth, ColNr lastVirtCol, Unt flags);
private void drawVerticalSeparator(Portal* po, int row);
private int statusline_row(Portal* po);
private void startDrawingHilite(Short hiId);
private void statusLineOrRuler(Portal* po, Boole draw_ruler);
private int utfc_char2bytes(int off, S buf);
private Boole screen_comp_differs(int off, Unt* characterCombiner);
private void start_search_hl(void);
private void charToScreen(Unt off, int row, int col);
private void screen_draw_rectangle(int row, int col, int height, int width, Boole invert);
private void redraw_block(int row, int end, Portal* po);
private void space_to_screenline(int off, Byte decoFlags);
private void clear_tabInds(void);
private void freeDrawObject(Draw* draw);
private int screenclear2(Boole doclear);
private void lineclear(Unt off, int width, Unt hiId);
private void lineinvalid(Unt off, int width);
private void drawLineWasClobbered(int screen_lnum);
private void linecopy(int to, int from, Portal* po);
private int can_clear(S p);
private int doPortalLines(
	Portal   *po,
	int row,
	int line_count,
	int mayclear,
	int del,
	Unt clearHiId
);
private void markFollowingPortalsForRedraw(Portal* po);
private void ruler(Portal* po, int always);
private void msg_pos_mode(void);
private void recording_mode(char flags);
private Unt get_encoded_char_adv(OUT S* p);
private S field_value_err(OUT ErrBuilder* errb, S fmt, S field);
private void statusLineCustom(Portal* po);
private int text_to_screenline(Portal* po, S text, int col);
private void copyTextWithDecos(int off, S buf, int len, VTermDeco flags);
private LineNr visibleLineDistanceFromCursor(Portal* po, LineNr lnum);
private void drawFoldedLine(Portal* po, Long foldCount, FoldInfo* foldinfo, LineNr lnum, int row);
private void drawPortal(Portal* po, UpdatePortalInfo u);
private void updatePortal(Portal* po, OUT Boole* didUpdateOnePortal);
private void overlayDeco(OUT Decoration* baseDeco, DecoOvInternal overlayingDeco);
private int useCursorLineHilite(Portal* po, LineNr lnum);
private void drawSignOrPad(Portal* po, DrawCtx* m);
private void drawLineNumber(OUT DrawCtx* m, Portal* po);
private void showbreakAndFiller(Portal* po, DrawCtx* m);
private int textprop_size_after_trunc(Portal* po, int padding, OUT Text* extra);
private void smoothFlushScreenLine(Portal* po, DrawCtx* m, Boole clear_end);
private void finalizeDrawingLineOnScreen(Portal* po, DrawCtx* m);
private void drawLineOnScreen_start(OUT DrawCtx* m, Boole save_extra);
private void drawLineOnScreen_continue(DrawCtx* m);
private void applyCursorlineHilite(DrawCtx* m);
private Boole drawLineContent(
		DrawCtx* m, Portal* port, Subcontext* c, SubSubcontext* sc, Unt currSymb
);
private void drawDiff(DrawCtx* m, Subcontext* c, Portal* port);
private PropType* drawTextProps(
	DrawCtx* m, Subcontext* c, OUT SubSubcontext* sc,
	Boole inLineBreak, PropType* textPropType,
	OUT Decoration* syntaxDeco, OUT Decoration* textPropDeco,
	OUT Decoration* textPropDeco_comb,
	Portal* port, OUT Unt* loopJump
);
private Unt getNextCharFromExtra(DrawCtx* m, OUT SubSubcontext* sc, Portal* port,
		Short searchDecoSaved, Decoration areaDecoSaved, OUT Boole* inLineBreak
);
private Unt getNextCharFromMain(DrawCtx* m, Subcontext* c, Portal* port, OUT SubSubcontext* sc,
		PropType* textPropType, Decoration textPropDeco
);
private void drawLineLoop(DrawCtx* m, Subcontext* c, Portal* port);
private int drawLineOnScreen(
	Portal* port,
	LineNr lnum,
	int startScreenRow,
	int endrow,
	int drawingOnlyNumberCol
);
private void drawTextLen_for_tabpanel(
	Unt tplmode,
	S p,
	Unt len,
	Decoration deco,
	Tabpanel* tapa,
	Boole isRight
);
private void draw_tabpanel_default(int tplmode, Tabpanel* tapa);
private void drawTabpanelUserdefined(int tplmode, Tabpanel* tapa);
private void fillRowsWithTwoCharsWithTailingArea(
	Unt tplmode,
	int row_start,
	int row_end,
	int col_start,
	int col_end,
	Decoration deco,
	Boole isRight
);
private void drawTabpanelPart(
	Unt tplmode,
	Unt col_start,
	Unt col_end,
	OUT Unt* pcurtab_row,
	OUT Unt* tabNr
);
private S startsWithPercentAndBang(Tabpanel* tapa);
private Text keyName(HiKey kv, S s);
private Text keyOf(HiKeyValue kv, S s);
private Text valueOf(HiKeyValue kv, S s);
private Boole sliceCmpToConst0(Text a, Arr(char) b, Unt len);
private int setDecoration(Text arg, OUT HiliteGroup* g);
private Boole getColorByName(OUT VTermColor* res, Text name);
private Boole setForeground(HiliteGroup* group, Text arg);
private Boole setBackground(HiliteGroup* group, Text arg);
private Boole setUnderline(OUT HiliteGroup* group, Text arg);
private S printColor(OUT Byte buf[static 4], VTermColor color);
private void printHilite(HiliteGroup* group);
private void printHiliteDeco(HiliteGroup* group);
private int comparerByGroupName(void const* a, void const* b);
private void printAllHiliteGroups();
private void printHiliteHeaderNew(HiliteGroup* group);
private Boole printHiliteHeaderWorker(
	int didHeader,   //did header already
	int lineLen,      //length of the part of the line that has been printed already
	HiliteGroup* group
);
private Boole printHiliteHeader(
	int didHeader,   //did header already
	int lineLen,     //length of the part of the line that has been printed already
	HiliteId hiId
);
private Boole linkHilite(HiliteGroup* group, Text toName);
private HiliteKey parseHiliteKey(Text key);
private Decoration writeToDecoration(HiliteGroup* restrict g);
private void parseHiliteArgs(OUT HiKey keys[static 3], OUT HiKeyValue kvs[static 5], S line);
private void clearHiliteWorker(OUT HiliteGroup* g);
private void set_normal_colors(void);
private Short hiResolveLinks(HiliteId hiId);
private HiliteGroup* resolveLinksByGroup(HiliteGroup* group);
private Bag * getDecorationDict(int hlDeco);
private Bag* toDict(Short hiId, int resolveLinks);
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
vterm_keyboard_unichar(VTerm* vt, Unt c, VTermModifier mod) {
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
		} else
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

private VTermScreenCallbacks screen_callbacks = {
	NULL, //sb_popline
	NULL  //sb_clear
};

private VTermStateFallbacks state_fallbacks = {
	NULL, //control
	NULL, //dcs
	NULL, //apc
	NULL, //pm
	NULL  //sos
};

//API functions

private void *
vMalloc(Unt size) {
	void* ptr = malloc(size);
	memset(ptr, 0, size);
	return ptr;
}

private VTerm *
vterm_build(VTermBuilder* builder) {
	//Need to bootstrap using the allocator function directly
	VTerm* vt = vMalloc(sizeof(VTerm));

	vt->rows = builder->rows;
	vt->cols = builder->cols;

	vt->parser.state = VT_NORMAL;

	vt->parser.cbdata    = NULL;

	vt->parser.emit_nul  = false;

	vt->outfunc = NULL;
	vt->outdata = NULL;

	vt->outbuffer_len = DEFAULT(builder->outbuffer_len, 4096);
	vt->outbuffer_cur = 0;
	vt->outbuffer = vMalloc(vt->outbuffer_len);

	vt->tmpbuffer_len = DEFAULT(builder->tmpbuffer_len, 4096);
	vt->tmpbuffer = vMalloc(vt->tmpbuffer_len);

	return vt;
}

private VTerm *
vterm_new_with_allocator(int rows, int cols) {
	VTermBuilder builder;
	memset(&builder, 0, sizeof(builder));
	builder.rows = rows;
	builder.cols = cols;
	return vterm_build(&builder);
}

private void
vterm_free(VTerm *vt) {
	if (vt->screen)
		vterm_screen_free(vt->screen);

	if (vt->state)
		vterm_state_free(vt->state);

	eeglFree(vt->outbuffer);
	eeglFree(vt->tmpbuffer);

	eeglFree(vt);
}

private void
vterm_get_size(const VTerm *vt, Unt *rowsp, Unt *colsp) {
	if (rowsp)
		*rowsp = vt->rows;
	if (colsp)
		*colsp = vt->cols;
}

private void
vterm_set_size(VTerm* vt, int rows, int cols) {
	if (rows < 1 || cols < 1)
		return;

	vt->rows = rows;
	vt->cols = cols;

	handle_resize(rows, cols, vt->parser.cbdata);
}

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

private void
vterm_scroll_rect(
		VRect rect,
		int downward,
		int rightward,
		int (*moverect)(VRect src, VRect dest, VScreen* user),
		int (*eraserect)(VRect rect, VScreen* user),
		VScreen* user
) {
	VRect src;
	VRect dest;

	if (abs(downward)  >= rect.endRow - rect.startRow ||
		abs(rightward) >= rect.endCol - rect.startCol) {
		//Scroll more than area; just erase the lot
		(*eraserect)(rect, user);
		return;
	}

	if (rightward >= 0) {
		//rect: [XXX................]
		//src:     [----------------]
		//dest: [----------------]
		//
		dest.startCol = rect.startCol;
		dest.endCol   = rect.endCol   - rightward;
		src.startCol  = rect.startCol + rightward;
		src.endCol    = rect.endCol;
	} else {
		//rect: [................XXX]
		//src:  [----------------]
		//dest:    [----------------]
		//
		int leftward = -rightward;
		dest.startCol = rect.startCol + leftward;
		dest.endCol   = rect.endCol;
		src.startCol  = rect.startCol;
		src.endCol    = rect.endCol - leftward;
	}

	if (downward >= 0) {
		dest.startRow = rect.startRow;
		dest.endRow   = rect.endRow   - downward;
		src.startRow  = rect.startRow + downward;
		src.endRow    = rect.endRow;
	} else {
		int upward = -downward;
		dest.startRow = rect.startRow + upward;
		dest.endRow   = rect.endRow;
		src.startRow  = rect.startRow;
		src.endRow    = rect.endRow - upward;
	}

	if (moverect)
		(*moverect)(dest, src, user);

	if (downward > 0)
		rect.startRow = rect.endRow - downward;
	ei(downward < 0)
		rect.endRow = rect.startRow - downward;

	if (rightward > 0)
		rect.startCol = rect.endCol - rightward;
	ei(rightward < 0)
		rect.endCol = rect.startCol - rightward;

	(*eraserect)(rect, user);
}

//}}}
//{{{unicode

//auxiliary function for binary search in interval table
private int
bisearch(Unt ucs, Interval* table, int max) {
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
//This implementation assumes that Unt characters are encoded in ISO 10646.

//#ifdef WCWIDTH_FUNCTION
////use a provided wcwidth() function
//pub int WCWIDTH_FUNCTION(Unt ucs);
//#else
//# define WCWIDTH_FUNCTION mk_wcwidth
//
//private int
//mk_wcwidth(Unt ucs) {
//	//test for 8-bit control characters
//	if (ucs == 0)
//		return 0;
//	if (ucs < 32 || (ucs >= 0x7f && ucs < 0xa0))
//		return -1;
//
//	//binary search in table of non-spacing characters
//	if (bisearch(ucs, combining, sizeof(combining) / sizeof(Interval) - 1))
//		return 0;
//
//	//if we arrive here, ucs is not a combining or C0/C1 control character
//
//	return 1 +
//	(ucs >= 0x1100 &&
//	(ucs <= 0x115f                    //Hangul Jamo init. consonants
//			|| ucs == 0x2329 || ucs == 0x232a
//			|| (ucs >= 0x2e80 && ucs <= 0xa4cf && ucs != 0x303f) //CJK ... Yi
//			|| (ucs >= 0xac00 && ucs <= 0xd7a3) //Hangul Syllables
//			|| (ucs >= 0xf900 && ucs <= 0xfaff) //CJK Compatibility Ideographs
//			|| (ucs >= 0xfe10 && ucs <= 0xfe19) //Vertical forms
//			|| (ucs >= 0xfe30 && ucs <= 0xfe6f) //CJK Compatibility Forms
//			|| (ucs >= 0xff00 && ucs <= 0xff60) //Fullwidth Forms
//			|| (ucs >= 0xffe0 && ucs <= 0xffe6)
//			|| (ucs >= 0x20000 && ucs <= 0x2fffd)
//			|| (ucs >= 0x30000 && ucs <= 0x3fffd)));
//}
//#endif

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
vterm_unicode_is_ambiguous(Unt codepoint) {
	return (bisearch(codepoint, ambiguous, sizeof(ambiguous) / sizeof(Interval) - 1)) ? 1 : 0;
}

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
vterm_unicode_width(Unt codepoint) {
	if (bisearch(codepoint, fullwidth, sizeof(fullwidth) / sizeof(fullwidth[0]) - 1))
		return 2;

	return wcwidth(codepoint);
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
		VState* state, VTermAttr attr,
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
	setpenattr(attr, val, state->screen);
}

private void
setpenattr_int(VState* state, VTermAttr attr, int number) {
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
setpenattr_col(VState* state, VTermAttr attr, VTermColor color) {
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
set_pen_col_ansi(VState* state, VTermAttr attr, Long col) {
	setpenattr_col(state, attr, col);
}

private void
stateSetDefaultColors( VState* state, VTermColor defaultFg, VTermColor defaultBg) {
	state->defaultFg = defaultFg;
	state->defaultBg = defaultBg;
}

private void
vterm_state_newpen(VState* state) {
	//90% grey so that pure white is brighter
	stateSetDefaultColors(state, state->defaultFg, state->defaultBg);
}

private void
vterm_state_resetpen(VState* state) {
	state->pen.flags = 0;
	state->pen.fg = state->defaultFg;
	setpenattr_col(state, VTERM_ATTR_FOREGROUND, state->defaultFg);
	state->pen.bg = state->defaultBg;
	setpenattr_col(state, VTERM_ATTR_BACKGROUND, state->defaultBg);
}

private void
vterm_state_savepen(VState *state, int save) {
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
		VState* state, OUT VTermColor* defaultFg, OUT VTermColor* defaultBg
) {
	*defaultFg = state->defaultFg;
	*defaultBg = state->defaultBg;
}

//Main function to apply decorations. SGR - ECMA-48 8.3.117
private void
vterm_state_setpen(VState* state, Long args[], int argcount) {
	int argi = 0;
	int value;

	while (argi < argcount) {
		//This logic is easier to do 'done' backwards; set it true, and make it
		//false again in the 'default' case
		int done = 1;

		Long arg;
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
			state->pen.fg = state->defaultFg;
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
			state->pen.bg = state->defaultBg;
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
			DEBUG_LOG1("vterm: Unhandled CSI SGR %ld\n", arg);
		}

		while(CSI_ARG_HAS_MORE(args[argi++]))
			{}
	}
}

//Forming termcode to change color
private int
vterm_state_getpen_color(VTermColor col, int argi, Long args[], Boole isFg) {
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
vterm_state_getpen(VState* state, Long args[], int) {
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
output_mouse(VState *state, int code, int pressed, int modifiers, int col, int row) {
	modifiers <<= 2;

	vterm_push_output_sprintf_ctrl(
			state->vt, C1_CSI, "<%d;%d;%d%c", code | modifiers, col + 1, row + 1, pressed ? 'M' : 'm'
	);
}

private void
vterm_mouse_move(VTerm *vt, int row, int col, VTermModifier mod) {
  VState *state = vt->state;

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
  VState *state = vt->state;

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

struct VScreen {
	VTerm* vt;
	VState* state;

	Terminal* term;

	VTermDamageSize damage_merge;
	//startRow == -1 => no damage
	VRect damaged;
	VRect pending_scrollrect;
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
screenClearCell(VScreen* screen, OUT ScreenCell* cell) {
  cell->chars[0] = 0;
  cell->deco = screen->pen;
}

private ScreenCell *
getcell(VScreen* screen, int row, int col) {
	if (row < 0 || (Unt)row >= screen->rows
		|| col < 0 || (Unt)col >= screen->cols
		|| !screen->buffer
	)
		return NULL;
	return screen->buffer + (screen->cols * row) + col;
}

private ScreenCell *
alloc_buffer(VScreen* screen, int rows, int cols) {
	ScreenCell* newBuffer = vMalloc(sizeof(ScreenCell) * rows * cols);

	for(int row = 0; row < rows; row++) {
		for(int col = 0; col < cols; col++) {
			screenClearCell(screen, &newBuffer[row * cols + col]);
		}
	}

	return newBuffer;
}

private void
damagerect(VScreen* screen, VRect rect) {
	VRect emit;

	switch(screen->damage_merge) {
	case VTERM_DAMAGE_CELL:
		//Always emit damage event
		emit = rect;
		break;

	case VTERM_DAMAGE_ROW:
		//Emit damage longer than one row. Try to merge with existing damage in the same row
		if (rect.endRow > rect.startRow + 1) {
			//Bigger than 1 line - flush existing, emit this
			vterm_screen_flush_damage(screen);
			emit = rect;
		} ei(screen->damaged.startRow == SHORT) {
			//None stored yet
			screen->damaged = rect;
			return;
		} ei(rect.startRow == screen->damaged.startRow) {
			//Merge with the stored line
			if (screen->damaged.startCol > rect.startCol)
				screen->damaged.startCol = rect.startCol;
			if (screen->damaged.endCol < rect.endCol)
				screen->damaged.endCol = rect.endCol;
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
		if (screen->damaged.startRow == SHORT)
			screen->damaged = rect;
		else {
			rect_expand(&screen->damaged, &rect);
		}
		return;

	default:
		DEBUG_LOG1("TODO: Maybe merge damage for level %d\n", screen->damage_merge);
		return;
	}

	handle_damage(emit, screen->term);
}

private void
damagescreen(VScreen *screen) {
  VRect rect = {0,0,0,0};
  rect.endRow = screen->rows;
  rect.endCol = screen->cols;

  damagerect(screen, rect);
}

private int
putglyph(VTermGlyphInfo* info, VTermPos pos, VScreen* screen) {
	ScreenCell* cell = getcell(screen, pos.row, pos.col);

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
		ScreenCell* onecell = getcell(screen, pos.row, pos.col + col);
		if (!onecell)
			break;
		onecell->chars[0] = UNT;
  }

	VRect rect;
	rect.startRow = pos.row;
	rect.endRow   = pos.row+1;
	rect.startCol = pos.col;
	rect.endCol   = pos.col+info->width;

	damagerect(screen, rect);

	return 1;
}

private void
pushLineFromRow(VScreen* screen, int row) {
	VTermPos pos;
	pos.row = row;
	for (pos.col = 0; pos.col < screen->cols; pos.col++)
		getScreenCell(screen, pos, OUT screen->sb_buffer + pos.col);

	handle_pushline(screen->cols, screen->sb_buffer, screen->term);
}

private int
moveRectImpl(VRect dest, VRect src, VScreen* screen) {
	if (dest.startRow == 0 && dest.startCol == 0        //starts top-left corner
		&& dest.endCol == screen->cols                     //full width
		&& screen->buffer == screen->buffers[BUFIDX_PRIMARY]  //not altscreen
	) {
		for(Unt row = 0; row < src.startRow; row++)
			pushLineFromRow(screen, row);
	}

	int cols = src.endCol - src.startCol;
	int downward = src.startRow - dest.startRow;

	int initRow, test_row, inc_row;
	if (downward < 0) {
		initRow = dest.endRow - 1;
		test_row = dest.startRow - 1;
		inc_row  = -1;
	} else {
		initRow = dest.startRow;
		test_row = dest.endRow;
		inc_row  = +1;
	}

	for(int row = initRow; row != test_row; row += inc_row) {
		memmove(
			getcell(screen, row, dest.startCol),
			getcell(screen, row + downward, src.startCol),
			cols * sizeof(ScreenCell)
		);
	}

	return 1;
}

private int
moverect_user(VRect dest, VRect src, VScreen* screen) {
	if (screen->damage_merge != VTERM_DAMAGE_SCROLL)
		//Avoid an infinite loop
		vterm_screen_flush_damage(screen);

	if (handle_moverect(dest, src, screen->term))
		return 1;

	damagerect(screen, dest);

	return 1;
}

private int
eraseImpl(VRect rect, VScreen* screen) {
	for(Unt row = rect.startRow; row < screen->state->rows && row < rect.endRow; row++) {
		for(Unt col = rect.startCol; col < rect.endCol; col++) {
			ScreenCell* cell = getcell(screen, row, col);

			if (!cell) {
				DEBUG_LOG2("vterm: eraseImpl() position invalid: %d / %d", row, col);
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
erase_user(VRect rect, VScreen* screen) {
	damagerect(screen, rect);
	return 1;
}

//Move "rect" "row_delta" down and "col_delta" right. Do not check boundaries.
private void
vterm_rect_move(VRect *rect, int row_delta, int col_delta) {
	rect->startRow += row_delta; rect->endRow += row_delta;
	rect->startCol += col_delta; rect->endCol += col_delta;
}

private int
erase(VRect rect, VScreen* user) {
	eraseImpl(rect, user);
	return erase_user(rect, user);
}

private int
scrollrect(VRect rect, int downward, int rightward, VScreen* screen) {
	if (screen->damage_merge != VTERM_DAMAGE_SCROLL) {
		vterm_scroll_rect(rect, downward, rightward, moveRectImpl, eraseImpl, screen);
		vterm_screen_flush_damage(screen);
		vterm_scroll_rect(rect, downward, rightward, moverect_user, erase_user, screen);
		return 1;
	}

	if (screen->damaged.startRow != SHORT && !rect_intersects(&rect, &screen->damaged)) {
		vterm_screen_flush_damage(screen);
	}

	if (screen->pending_scrollrect.startRow == SHORT) {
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

	vterm_scroll_rect(rect, downward, rightward, moveRectImpl, eraseImpl, screen);

	if (screen->damaged.startRow == SHORT)
		return 1;

	if (rect_contains(&rect, &screen->damaged)) {
		//Scroll region entirely contains the damage; just move it
		vterm_rect_move(&screen->damaged, -downward, -rightward);
		rect_clip(&screen->damaged, &rect);
	}
	//There are a number of possible cases here, but lets restrict this to only
	//the common case where we might actually gain some performance by
	//optimising it. Namely, a vertical scroll that neatly cuts the damage region in half.
	ei (rect.startCol <= screen->damaged.startCol
			&& rect.endCol >= screen->damaged.endCol
			&& rightward == 0
	) {
		if (screen->damaged.startRow >= rect.startRow
				&& screen->damaged.startRow  < rect.endRow
		) {
			screen->damaged.startRow -= downward;
			if (screen->damaged.startRow < rect.startRow)
				screen->damaged.startRow = rect.startRow;
			if (screen->damaged.startRow > rect.endRow)
				screen->damaged.startRow = rect.endRow;
		}
		if (screen->damaged.endRow >= rect.startRow && screen->damaged.endRow  < rect.endRow) {
			screen->damaged.endRow -= downward;
			if (screen->damaged.endRow < rect.startRow)
				screen->damaged.endRow = rect.startRow;
			if (screen->damaged.endRow > rect.endRow)
				screen->damaged.endRow = rect.endRow;
		}
	} else {
		DEBUG_LOG2("TODO: Just flush and redo damaged=" STRFrect " rect=" STRFrect "\n",
		ARGSrect(screen->damaged), ARGSrect(rect));
	}

	return 1;
}

private int
movecursor(VTermPos pos, VTermPos oldpos, int visible, VScreen* screen) {
	return handle_movecursor(pos, oldpos, visible, screen->term);
}

//Set user screen properties
private int
setpenattr(VTermAttr attr, VTermValue* val, VScreen* screen) {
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
settermprop(VTermProp prop, VTermValue* val, VScreen* screen) {
	switch(prop) {
	case VTERM_PROP_ALTSCREEN:
		if (val->boolean && !screen->buffers[BUFIDX_ALTSCREEN])
			return 0;

		screen->buffer = val->boolean
			? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];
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

	return handle_settermprop(prop, val, screen->term);
}

//How many cells are non-blank
//Returns the position of the first blank cell in the trailing blank end
private int
line_popcount(ScreenCell* buffer, int row, int, int cols) {
	int col;
	for (col = cols - 1; col >= 0 && buffer[row * cols + col].chars[0] == 0; col--) {
	}
	return col + 1;
}

#define REFLOW (screen->reflow)

private void
resize_buffer(
	VScreen* screen, int bufidx, int newRows, int newCols, int active,
	VTermStateFields* statefields
) {
	int old_rows = screen->rows;
	int old_cols = screen->cols;

	ScreenCell* oldBuffer = screen->buffers[bufidx];
	VTermLineInfo* old_lineinfo = statefields->lineinfos[bufidx];

	ScreenCell* newBuffer = vMalloc(sizeof(ScreenCell) * newRows * newCols);
	VTermLineInfo* new_lineinfo = vMalloc(sizeof(new_lineinfo[0]) * newRows);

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
			width += line_popcount(oldBuffer, row, old_rows, old_cols);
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
				&newBuffer[downwards*newCols], &newBuffer[0], rowcount*newCols*sizeof(ScreenCell)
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
				newBuffer[new_row * newCols + new_col] = oldBuffer[old_row * old_cols + old_col];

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
				screenClearCell(screen, &newBuffer[new_row * newCols + new_col]);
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
	//"newRows" is one. We don't want to crash, so until the above code is fixed let's just set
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
		for(int row = 0; row <= old_row; row++)
			pushLineFromRow(screen, row);
		if (active)
			statefields->pos.row -= (old_row + 1);
	}
	if (screen_callbacks.sb_popline && new_row >= 0 && bufidx == BUFIDX_PRIMARY) {
		//Try to backfill rows by popping scrollback buffer
		while(new_row >= 0) {
			VTermPos pos;
			if (!(screen_callbacks.sb_popline(old_cols, screen->sb_buffer, screen->term)))
				break;

			pos.row = new_row;
			for(pos.col = 0;
				pos.col < (Unt)old_cols && pos.col < (Unt)newCols;
				pos.col++
			) {
				ScreenCell* src = &screen->sb_buffer[pos.col];
				ScreenCell* dst = &newBuffer[pos.row * newCols + pos.col];

				for(int i = 0; i < MAX_COMBINED_SYMBOLS; i++) {
					dst->chars[i] = src->chars[i];
					if (!src->chars[i])
						break;
				}

				dst->deco = src->deco;
			}
			for( ; (int)pos.col < newCols; pos.col++)
				screenClearCell(screen, &newBuffer[pos.row * newCols + pos.col]);
			new_row--;

			if (active)
				statefields->pos.row++;
		}
	}
	if (new_row >= 0) {
		//Scroll new rows back up to the top and fill in blanks at the bottom
		int moverows = newRows - new_row - 1;
		memmove(
			&newBuffer[0],
			&newBuffer[(new_row + 1) * newCols],
			moverows * newCols * sizeof(ScreenCell)
		);
		memmove(&new_lineinfo[0], &new_lineinfo[new_row + 1], moverows * sizeof(new_lineinfo[0]));

		new_cursor.row -= (new_row + 1);

		for(new_row = moverows; new_row < newRows; new_row++) {
			for(int col = 0; col < newCols; col++)
				screenClearCell(screen, &newBuffer[new_row * newCols + col]);
			new_lineinfo[new_row] = (VTermLineInfo){ 0 };
		}
	}

	eeglFree(oldBuffer);
	screen->buffers[bufidx] = newBuffer;

	eeglFree(old_lineinfo);
	statefields->lineinfos[bufidx] = new_lineinfo;

	if (active)
		statefields->pos = new_cursor;

	return;
}

private int
resize(Short newRows, Short newCols, VTermStateFields* fields, VScreen* screen) {
	int altscreen_active = (screen->buffers[BUFIDX_ALTSCREEN]
			&& screen->buffer == screen->buffers[BUFIDX_ALTSCREEN]);

	int old_rows = (int)screen->rows;
	int old_cols = (int)screen->cols;

	if (newCols > old_cols) {
		//Ensure that ->sb_buffer is large enough for a new or and old row
		eeglFree(screen->sb_buffer);

		if (newCols > VTERM_MAX_COLS)
			newCols = VTERM_MAX_COLS;

		screen->sb_buffer = vMalloc(sizeof(ScreenCell) * newCols);
	}

	if (newRows > VTERM_MAX_ROWS)
		newRows = VTERM_MAX_ROWS;

	resize_buffer(screen, 0, newRows, newCols, !altscreen_active, fields);
	if (screen->buffers[BUFIDX_ALTSCREEN])
		resize_buffer(screen, 1, newRows, newCols, altscreen_active, fields);
	ei(newRows != (int)old_rows) {
		//We don't need a full resize of the altscreen because it isn't enabled
		//but we should at least keep the lineinfo the right size
		eeglFree(fields->lineinfos[BUFIDX_ALTSCREEN]);

		VTermLineInfo* new_lineinfo = vMalloc(sizeof(new_lineinfo[0]) * newRows);
		for (int row = 0; row < newRows; row++)
			new_lineinfo[row] = (VTermLineInfo){ 0 };

		fields->lineinfos[BUFIDX_ALTSCREEN] = new_lineinfo;
	}

	screen->buffer = altscreen_active
		? screen->buffers[BUFIDX_ALTSCREEN] : screen->buffers[BUFIDX_PRIMARY];

	screen->rows = newRows;
	screen->cols = newCols;

	if (newCols <= (int)old_cols) {
		if (screen->sb_buffer)
			eeglFree(screen->sb_buffer);

		screen->sb_buffer = malloc(sizeof(ScreenCell) * newCols);
	}

	damagescreen(screen);

	handle_resize(newRows, newCols, screen->term);

	return 1;
}

private int
setlineinfo(Short row, VTermLineInfo* newinfo, VTermLineInfo* oldinfo, VScreen* screen) {
	if (newinfo->doublewidth != oldinfo->doublewidth
		|| newinfo->doubleheight != oldinfo->doubleheight
	) {
		for(Short col = 0; col < screen->cols; col++) {
			ScreenCell* cell = getcell(screen, row, col);
			if (!cell) {
				DEBUG_LOG2("vterm: setlineinfo() position invalid: %d / %d", row, col);
				return 1;
			}
		}

		VRect rect;
		rect.startRow = row;
		rect.endRow   = row + 1;
		rect.startCol = 0;
		rect.endCol   = newinfo->doublewidth ? screen->cols / 2 : screen->cols;
		damagerect(screen, rect);

		if (newinfo->doublewidth) {
			rect.startCol = screen->cols / 2;
			rect.endCol   = screen->cols;

			eraseImpl(rect, screen);
		}
	}

	return 1;
}

private Boole
sb_clear(VScreen* screen) {
	return (screen_callbacks.sb_clear && (*screen_callbacks.sb_clear)(screen->term));
}

private VTermStateCallbacks state_cbs = {
	NULL, //moverect
	NULL //initpen
};

//Allocate a new screen and return it. Return NULL when out of memory.
private VScreen *
screen_new(VTerm* vt) {
	VState* state = vterm_obtain_state(vt);
	if (!state)
		return NULL;

	VScreen* screen = malloc(sizeof(VScreen));
	Unt rows, cols;
	vterm_get_size(vt, OUT &rows, OUT &cols);

	screen->vt = vt;
	screen->state = state;

	screen->damage_merge = VTERM_DAMAGE_CELL;
	screen->damaged.startRow = -1;
	screen->pending_scrollrect.startRow = -1;

	screen->rows = rows;
	screen->cols = cols;

	screen->global_reverse = false;
	screen->reflow = false;

	screen->term    = NULL;

	screen->buffers[BUFIDX_PRIMARY] = alloc_buffer(screen, rows, cols);

	screen->buffer = screen->buffers[BUFIDX_PRIMARY];

	screen->sb_buffer = malloc(sizeof(ScreenCell) * cols);

	vterm_state_set_callbacks(screen->state, screen);

	return screen;
}

private void
vterm_screen_free(VScreen* screen) {
	eeglFree(screen->buffers[BUFIDX_PRIMARY]);
	eeglFree(screen->buffers[BUFIDX_ALTSCREEN]);

	eeglFree(screen->sb_buffer);

	eeglFree(screen);
}

//hard reset
private void
vterm_screen_reset(VScreen *screen) {
	screen->damaged.startRow = -1;
	screen->pending_scrollrect.startRow = -1;
	vterm_state_reset(screen->state, true);
	vterm_screen_flush_damage(screen);
}

private Unt
insertCharsIntoBuf(VScreen* screen, OUT void* buffer, Unt len, VRect rect) {
	Unt outpos = 0;
	int padding = 0;

#define PUT(c)                                            \
	Unt thislen = utf8_seqlen(c);                          \
	if (buffer && outpos + thislen <= len)                 \
		outpos += fill_utf8((c), (Byte *)buffer + outpos);  \
	else                                                   \
		outpos += thislen;

	for (Unt row = rect.startRow; row < rect.endRow; row++) {
		for (Unt col = rect.startCol; col < rect.endCol; col++) {
			ScreenCell* cell = getcell(screen, row, col);

			if (!cell) {
				DEBUG_LOG2("vterm: insertCharsIntoBuf() position invalid: %d / %d", row, col);
				return 1;
			}
			if (cell->chars[0] == 0)
				//Erased cell, might need a space
				padding++;
			ei(cell->chars[0] == UNT)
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

		if ((int)row < rect.endRow - 1) {
			PUT(UNICODE_LINEFEED);
			padding = 0;
		}
	}

	return outpos;
}

private Unt
vterm_screen_get_text(VScreen* screen, S str, Unt len, VRect rect) {
	return insertCharsIntoBuf(screen, str, len, rect);
}

//Copy internal to external representation of a screen cell
private int
getScreenCell(VScreen* screen, VTermPos pos, OUT ScreenCell* cell) {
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

private VScreen *
vterm_obtain_screen(VTerm *vt) {
	if (vt->screen)
		return vt->screen;

	vt->screen = screen_new(vt);
	return vt->screen;
}

private void
vterm_screen_enable_altscreen(VScreen *screen, int altscreen) {
	if (!screen->buffers[BUFIDX_ALTSCREEN] && altscreen) {
		Unt rows, cols;
		vterm_get_size(screen->vt, &rows, &cols);

		screen->buffers[BUFIDX_ALTSCREEN] = alloc_buffer(screen, rows, cols);
	}
}

private void
vterm_screen_flush_damage(VScreen *screen) {
	if (screen->pending_scrollrect.startRow != SHORT) {
		vterm_scroll_rect(
				screen->pending_scrollrect, screen->pending_scroll_downward,
				screen->pending_scroll_rightward,
				moverect_user, erase_user, screen
		);

		screen->pending_scrollrect.startRow = SHORT;
	}

	if (screen->damaged.startRow != SHORT) {
		handle_damage(screen->damaged, screen->term);
		screen->damaged.startRow = SHORT;
	}
}

//}}}
//{{{parser

#undef DEBUG_PARSER

private int
is_intermed(unsigned char c) {
	return c >= 0x20 && c <= 0x2f;
}

private void
do_control(VTerm* vt, Byte control) {
	if (on_control(control, vt->parser.cbdata))
		return;

	DEBUG_LOG1("vterm: Unhandled control 0x%02x\n", control);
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

	if (on_csi(
			vt->parser.v.csi.leaderlen ? vt->parser.v.csi.leader : NULL,
			vt->parser.v.csi.args,
			vt->parser.v.csi.argi,
			vt->parser.intermedlen ? vt->parser.intermed : NULL,
			command,
			vt->parser.cbdata
		)
	)
		return;

  DEBUG_LOG1("vterm: Unhandled CSI %c\n", command);
}

private void
do_escape(VTerm* vt, Byte command) {
	Byte seq[INTERMED_MAX + 1];

	Unt len = vt->parser.intermedlen;
	strncpy((char*)seq, (char*)vt->parser.intermed, len);
	seq[len++] = command;
	seq[len]   = 0;

	if (on_escape(seq, len, vt->parser.cbdata))
		return;
	DEBUG_LOG1("vterm: Unhandled escape ESC 0x%02x\n", command);
}

private void
string_fragment(VTerm* vt, S str, Unt len, int final) {
	VTermStringFragment frag;

	frag.str = str;
	frag.len = len;
	frag.initial = vt->parser.string_initial;
	frag.final = final;

	switch(vt->parser.state) {
	case VT_OSC:
		on_osc(vt->parser.v.osc.command, frag, vt->parser.cbdata);
		break;

	case VT_DCS:
			on_dcs(
				vt->parser.v.dcs.command, vt->parser.v.dcs.commandlen, frag, vt->parser.cbdata
			);
		break;

	case VT_APC:
		on_apc(frag, vt->parser.cbdata);
		break;

	case VT_PM:
		on_pm(frag, vt->parser.cbdata);
		break;

	case VT_SOS:
		on_sos(frag, vt->parser.cbdata);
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
vterm_input_write(VTerm* vt, S bytes, Unt len) {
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
			if (!vt->parser.intermedlen
					&& c >= 0x40 && c < 0x60
					&& ((!IS_STRING_STATE() || c == 0x5c))
			) {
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
				Unt eaten = on_text(bytes + pos, len - pos, vt->parser.cbdata);
				if (eaten == 0) {
					DEBUG_LOG("vterm: Text callback did not consume any input\n");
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

//}}}
//{{{state

#define strneq(a,b,n) (strncmp(a,b,n)==0)

#if defined(DEBUG) && DEBUG > 1
# define DEBUG_GLYPH_COMBINE
#endif

//Some convenient wrappers to make callback functions easier

private void
statePutglyph(VState* state, Unt chars[], int width, VTermPos pos) {
	VTermGlyphInfo info;

	info.chars = chars;
	info.width = width;

	if (putglyph(&info, pos, state->screen))
		return;

	DEBUG_LOG3("vterm: Unhandled putglyph U+%04x at (%d,%d)\n", chars[0], pos.col, pos.row);
}

private void
updatecursor(VState* state, VTermPos* oldpos, Boole cancel_phantom) {
	if (state->pos.col == oldpos->col && state->pos.row == oldpos->row)
		return;

	if (cancel_phantom)
		state->at_phantom = 0;

	if (movecursor( state->pos, *oldpos, state->mode.cursor_visible, state->screen))
		return;
}

private void
stateErase(VState* state, VRect rect) {
	if (rect.endCol == state->cols) {
		//If we're erasing the final cells of any lines, cancel the continuation
		//marker on the subsequent line
		for(Short row = rect.startRow + 1; row < rect.endRow + 1 && row < state->rows; row++)
			state->lineinfo[row].continuation = 0;
	}

	if (erase(rect, state->screen))
		return;
}

private VState*
vterm_state_new(VTerm* vt) {
	VState* state = malloc(sizeof(VState));
	state->vt = vt;

	state->rows = vt->rows;
	state->cols = vt->cols;

	state->mouse_col     = 0;
	state->mouse_row     = 0;
	state->mouse_buttons = 0;

	state->screen        = NULL;

	state->selection.user      = NULL;
	state->selection.buffer    = NULL;

	vterm_state_newpen(state);

	state->combine_chars_size = 16;
	state->combine_chars = malloc( state->combine_chars_size * sizeof(state->combine_chars[0]));

	state->tabstops = vMalloc((state->cols + 7) / 8);

	state->lineinfos[BUFIDX_PRIMARY]   = vMalloc(state->rows * sizeof(VTermLineInfo));
	//TODO: Make an 'enable' function
	state->lineinfos[BUFIDX_ALTSCREEN] = vMalloc(state->rows * sizeof(VTermLineInfo));
	state->lineinfo = state->lineinfos[BUFIDX_PRIMARY];

	return state;
}

private void
vterm_state_free(VState* state) {
	eeglFree(state->tabstops);
	eeglFree(state->lineinfos[BUFIDX_PRIMARY]);
	eeglFree(state->lineinfos[BUFIDX_ALTSCREEN]);
	eeglFree(state->combine_chars);
	eeglFree(state);
}

//Scroll (downward rightward) but not by more than the dimensions of  "rect"
private void
scroll(VState* state, VRect rect, int downward, int rightward) {
	if (downward == 0 && rightward == 0)
		return;

	int rows = rect.endRow - rect.startRow;
	if (downward > rows)
		downward = rows;
	ei(downward < -rows)
		downward = -rows;

	int cols = rect.endCol - rect.startCol;
	if (rightward > cols)
		rightward = cols;
	ei(rightward < -cols)
		rightward = -cols;

	//Update lineinfo if full line
	if (rect.startCol == 0 && rect.endCol == state->cols && rightward == 0) {
		int height = rect.endRow - rect.startRow - abs(downward);
		VTermLineInfo zeroLineInfo = {0x0};

		if (downward > 0) {
			memmove(
					state->lineinfo + rect.startRow,
					state->lineinfo + rect.startRow + downward,
					height * sizeof(state->lineinfo[0])
			);
			for (int row = rect.endRow - downward; row < rect.endRow; row++)
				state->lineinfo[row] = zeroLineInfo;
		} else {
			memmove(
					state->lineinfo + rect.startRow - downward,
					state->lineinfo + rect.startRow,
					height * sizeof(state->lineinfo[0])
			);
			for (int row = rect.startRow; row < rect.startRow - downward; row++)
				state->lineinfo[row] = zeroLineInfo;
		}
	}

	if (scrollrect(rect, downward, rightward, state->screen))
		return;

	vterm_scroll_rect(
		rect, downward, rightward, state_cbs.moverect, &erase, state->screen
	);
}

private void
linefeed(VState* state) {
	if (state->pos.row == SCROLLREGION_BOTTOM(state) - 1) {
		VRect rect;
		rect.startRow = state->scrollregion_top;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = SCROLLREGION_LEFT(state);
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 1, 0);
	} ei(state->pos.row < state->rows-1)
		state->pos.row++;
}

private void
grow_combine_buffer(VState* state) {
  Unt  new_size = state->combine_chars_size * 2;
  Arr(Unt) new_chars = vMalloc(new_size * sizeof(new_chars[0]));

  memcpy(new_chars, state->combine_chars, state->combine_chars_size * sizeof(new_chars[0]));

  eeglFree(state->combine_chars);

  state->combine_chars = new_chars;
  state->combine_chars_size = new_size;
}

private void
set_col_tabstop(VState *state, int col) {
	unsigned char mask = 1 << (col & 7);
	state->tabstops[col >> 3] |= mask;
}

private void
clear_col_tabstop(VState* state, int col) {
	unsigned char mask = 1 << (col & 7);
	state->tabstops[col >> 3] &= ~mask;
}

private int
is_col_tabstop(VState* state, int col) {
	Byte mask = 1 << (col & 7);
	return state->tabstops[col >> 3] & mask;
}

private int
is_cursor_in_scrollregion(VState* state) {
	if (state->pos.row < state->scrollregion_top || state->pos.row >= SCROLLREGION_BOTTOM(state)
	|| state->pos.col < SCROLLREGION_LEFT(state) || state->pos.col >= SCROLLREGION_RIGHT(state)
	)
		return 0;
	else
		return 1;
}

private void
tab(VState* state, int count, int direction) {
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
set_lineinfo(VState* state, int row, Boole force) {
	VTermLineInfo info = state->lineinfo[row];
	if (setlineinfo(row, &info, state->lineinfo + row, state->screen) || force)
		state->lineinfo[row] = info;
}

private int
on_text(S, Unt, VState* state) {
	int npoints = 0;
	Unt eaten = 0;
	int i = 0;

	VTermPos oldpos = state->pos;

	//We'll have at most len codepoints, plus one from a previous incomplete sequence.
	Arr(Unt) codepoints = (Unt*)(state->vt->tmpbuffer);

	//There's a chance UTF-8 hasn't found enough bytes yet for even a single codepoint
	if (!npoints) {
		return (int)eaten;
	}

	if (state->gsingle_set && npoints)
		state->gsingle_set = 0;

	//This is a combining char. that needs to be merged with the previous glyph output
	if (utf_iscomposing(codepoints[i])) {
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
			while(i < npoints && utf_iscomposing(codepoints[i])) {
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
			DEBUG_LOG("vterm: TODO: Skip over split char+combining\n");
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
			if (!utf_iscomposing(codepoints[glyph_ends]))
				break;
		}

		Arr(Unt) chars = vMalloc((MAX_COMBINED_SYMBOLS + 1) * 4);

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

		while(i < npoints && utf_iscomposing(codepoints[i]))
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
		VRect rect;
		rect.startRow = state->pos.row;
		rect.endRow   = state->pos.row + 1;
		rect.startCol = state->pos.col;
		rect.endCol   = THISROWWIDTH(state);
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
		eeglFree(chars);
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
on_control(Byte control, VState* state) {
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
			getScreenCell(state->vt->screen, leadpos, OUT &cell);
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
			VRect rect;
			rect.startRow = state->scrollregion_top;
			rect.endRow   = SCROLLREGION_BOTTOM(state);
			rect.startCol = SCROLLREGION_LEFT(state);
			rect.endCol   = SCROLLREGION_RIGHT(state);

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
		if (state_fallbacks.control && (*state_fallbacks.control)(control, state->fbdata))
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
settermprop_bool(VState* state, VTermProp prop, Boole v) {
	VTermValue val;
	val.boolean = v;
	return vterm_state_set_termprop(state, prop, &val);
}

private int
settermprop_int(VState* state, VTermProp prop, int v) {
	VTermValue val;
	val.number = v;
	return vterm_state_set_termprop(state, prop, &val);
}

private int
settermprop_string(VState* state, VTermProp prop, VTermStringFragment frag) {
	VTermValue val;

	val.string = frag;
	return vterm_state_set_termprop(state, prop, &val);
}

private void
savecursor(VState* state, int save) {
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
on_escape(Arr(Byte) bytes, Unt len, VState* state) {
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
			Unt eGlyph[] = { 'E', 0 };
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
		vterm_state_reset(state, true);
		movecursor(state->pos, oldpos, state->mode.cursor_visible, state->screen);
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
set_mode(VState* state, int num, int val) {
	switch(num) {
	case 4: //IRM - ECMA-48 7.2.10
		state->mode.insert = val;
		break;

	case 20: //LNM - ANSI X3.4-1977
		state->mode.newline = val;
		break;

	default:
		DEBUG_LOG1("vterm: Unknown mode %d\n", num);
		return;
	}
}

private void
request_dec_mode(VState* state, int num) {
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
	Long args[],
	int argcount,
	S intermed,
	Byte command,
	VState* state
) {
	int leader_byte = 0;
	int intermed_byte = 0;
	Boole cancel_phantom = true;
	VTermPos oldpos = state->pos;
	int handled = 1;

	//Some temporaries for later code
	int count, val;
	Unt row, col;
	VRect rect;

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

		rect.startRow = state->pos.row;
		rect.endRow   = state->pos.row + 1;
		rect.startCol = state->pos.col;
		if (state->mode.leftrightmargin)
			rect.endCol = SCROLLREGION_RIGHT(state);
		else
			rect.endCol = THISROWWIDTH(state);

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
					getScreenCell(state->vt->screen, p, OUT &c0);
					p.col++;
					getScreenCell(state->vt->screen, p, OUT &c1);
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
			rect.startRow = state->pos.row; rect.endRow = state->pos.row + 1;
			rect.startCol = state->pos.col; rect.endCol = state->cols;
			if (rect.endCol > rect.startCol)
				stateErase(state, rect);

			rect.startRow = state->pos.row + 1; rect.endRow = state->rows;
			rect.startCol = 0;
			for (row = rect.startRow; row < rect.endRow; row++)
				set_lineinfo(state, row, true);
			if (rect.endRow > rect.startRow)
				stateErase(state, rect);
			break;

	case 1:
		rect.startRow = 0; rect.endRow = state->pos.row;
		rect.startCol = 0; rect.endCol = state->cols;
		for(row = rect.startRow; row < rect.endRow; row++)
			set_lineinfo(state, row, true);
		if (rect.endCol > rect.startCol)
			stateErase(state, rect);

		rect.startRow = state->pos.row; rect.endRow = state->pos.row + 1;
		rect.endCol = state->pos.col + 1;
		if (rect.endRow > rect.startRow)
			stateErase(state, rect);
		break;

	case 2:
		rect.startRow = 0; rect.endRow = state->rows;
		rect.startCol = 0; rect.endCol = state->cols;
		for (row = rect.startRow; row < rect.endRow; row++)
			set_lineinfo(state, row, true);
		stateErase(state, rect);
		break;

		case 3:
			if (sb_clear(state->screen))
				return 1;
			break;
		}
		break;

	case 0x4b: //EL - ECMA-48 8.3.41
	case LEADER('?', 0x4b): //DECSEL - Selective Erase in Line
		rect.startRow = state->pos.row;
		rect.endRow   = state->pos.row + 1;

		switch(CSI_ARG(args[0])) {
		case CSI_ARG_MISSING:
		case 0:
			rect.startCol = state->pos.col; rect.endCol = THISROWWIDTH(state); break;
		case 1:
			rect.startCol = 0; rect.endCol = state->pos.col + 1; break;
		case 2:
			rect.startCol = 0; rect.endCol = THISROWWIDTH(state); break;
		default:
		return 0;
		}

		if (rect.endCol > rect.startCol)
			stateErase(state, rect);

		break;

	case 0x4c: //IL - ECMA-48 8.3.67
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.startRow = state->pos.row;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = SCROLLREGION_LEFT(state);
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, -count, 0);

		break;

	case 0x4d: //DL - ECMA-48 8.3.32
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.startRow = state->pos.row;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = SCROLLREGION_LEFT(state);
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, count, 0);

		break;

	case 0x50: //DCH - ECMA-48 8.3.26
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.startRow = state->pos.row;
		rect.endRow   = state->pos.row + 1;
		rect.startCol = state->pos.col;
		if (state->mode.leftrightmargin)
			rect.endCol = SCROLLREGION_RIGHT(state);
		else
			rect.endCol = THISROWWIDTH(state);

		scroll(state, rect, 0, count);

		break;

	case 0x53: //SU - ECMA-48 8.3.147
		count = CSI_ARG_COUNT(args[0]);

		rect.startRow = state->scrollregion_top;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = SCROLLREGION_LEFT(state);
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, count, 0);

		break;

	case 0x54: //SD - ECMA-48 8.3.113
		count = CSI_ARG_COUNT(args[0]);

		rect.startRow = state->scrollregion_top;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = SCROLLREGION_LEFT(state);
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, -count, 0);

		break;

	case 0x58: //ECH - ECMA-48 8.3.38
		count = CSI_ARG_COUNT(args[0]);

		rect.startRow = state->pos.row;
		rect.endRow   = state->pos.row + 1;
		rect.startCol = state->pos.col;
		rect.endCol   = state->pos.col + count;
		UBOUND(rect.endCol, THISROWWIDTH(state));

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
			Long arg;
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
			vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "?%du", state->mode.kitty_keyboard);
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
			vterm_push_output_sprintf_ctrl(
				state->vt, C1_CSI, "%s%d;%dR", qmark, state->pos.row + 1, state->pos.col + 1
			);
			break;
		}
		break;
		}


	case INTERMED('!', 0x70): //DECSTR - DEC soft terminal reset
		vterm_state_reset(state, false);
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

		rect.startRow = state->scrollregion_top;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = state->pos.col;
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 0, -count);

		break;

	case INTERMED('\'', 0x7E): //DECDC
		count = CSI_ARG_COUNT(args[0]);

		if (!is_cursor_in_scrollregion(state))
			break;

		rect.startRow = state->scrollregion_top;
		rect.endRow   = SCROLLREGION_BOTTOM(state);
		rect.startCol = state->pos.col;
		rect.endCol   = SCROLLREGION_RIGHT(state);

		scroll(state, rect, 0, count);

		break;

	default:
		handled = 0;
		break;
	}

	if (!handled) {
		if (parse_csi(leader, args, argcount, intermed, command, state->fbdata))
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

private void
osc_selection(VState* state, VTermStringFragment frag) {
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
		return;
	}

	if (state->tmp.selection.state == SELECTION_INVALID)
		return;
}

private int
on_osc(int command, VTermStringFragment frag, VState* state) {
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
		osc_selection(state, frag);

		return 1;

	default:
		if (parse_osc(command, frag, state->fbdata))
			return 1;
	}

	return 0;
}

private void
request_status_string(VState* state, VTermStringFragment frag) {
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
		Long args[20];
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
		default: reply = 6; break; //VTERM_PROP_CURSORSHAPE_BAR_LEFT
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
on_dcs(S command, Unt commandlen, VTermStringFragment frag, VState* state) {
	if (commandlen == 2 && strneq((char*)command, "$q", 2)) {
		request_status_string(state, frag);
		return 1;
	} ei(on_dcs(command, commandlen, frag, state->fbdata))
		return 1;

	DEBUG_LOG2("vterm: Unhandled DCS %.*s\n", (int)commandlen, command);
	return 0;
}

private int
on_apc(VTermStringFragment frag, VState* state) {
	if (state_fallbacks.apc && (*state_fallbacks.apc)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all APCs are unhandled
	return 0;
}

private int
on_pm(VTermStringFragment frag, VState* state) {
	if (state_fallbacks.pm && (*state_fallbacks.pm)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all PMs are unhandled
	return 0;
}

private int
on_sos(VTermStringFragment frag, VState* state) {
	if (state_fallbacks.sos && (*state_fallbacks.sos)(frag, state->fbdata))
		return 1;

	//No DEBUG_LOG because all SOSs are unhandled
	return 0;
}

//Return true if success
private Boole
on_resize(Short rows, Short cols, VState* state) {
	VTermPos oldpos = state->pos;

	if (cols != state->cols) {
		S newtabstops = vMalloc((cols + 7) / 8);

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

		eeglFree(state->tabstops);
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

	resize(rows, cols, OUT &fields, state->screen);
	state->pos = fields.pos;

	state->lineinfos[0] = fields.lineinfos[0];
	state->lineinfos[1] = fields.lineinfos[1];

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

//Return the existing state or create a new one. Return NULL when out of memory.
private VState *
vterm_obtain_state(VTerm* vt) {
	if (vt->state)
		return vt->state;

	VState* state = vterm_state_new(vt);
	if (!state)
		return NULL;
	vt->state = state;

	vt->parser.cbdata = state;
	return state;
}

private void
vterm_state_reset(VState* state, Boole hard) {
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

	for(Unt col = 0; col < state->cols; col++) {
		if (col % 8 == 0)
			set_col_tabstop(state, col);
		else
			clear_col_tabstop(state, col);
	}

	for (Unt row = 0; row < state->rows; row++)
		set_lineinfo(state, row, true);

	if (state_cbs.initpen)
		(*state_cbs.initpen)(state->screen);

	vterm_state_resetpen(state);

	state->gl_set = 0;
	state->gr_set = 1;
	state->gsingle_set = 0;

	//Initialise the props
	settermprop_bool(state, VTERM_PROP_CURSORVISIBLE, 1);
	settermprop_bool(state, VTERM_PROP_CURSORBLINK, 1);
	settermprop_int (state, VTERM_PROP_CURSORSHAPE, VTERM_PROP_CURSORSHAPE_BLOCK);

	if (hard) {
		state->pos.row = 0;
		state->pos.col = 0;
		state->at_phantom = 0;

		VRect rect = { 0, 0, 0, 0 };
		rect.endRow = state->rows;
		rect.endCol =  state->cols;
		stateErase(state, rect);
	}
}

private void
vterm_state_get_cursorpos(VState* state, VTermPos* cursorpos) {
	*cursorpos = state->pos;
}

private void
vterm_state_get_mousestate(VState* state, VTermMouseState* mousestate) {
	mousestate->pos.col = state->mouse_col;
	mousestate->pos.row = state->mouse_row;
	mousestate->buttons = state->mouse_buttons;
	mousestate->flags = state->mouse_flags;
}

private void
vterm_state_set_callbacks(VState* state, VScreen* user) {
	if (user) {
		state->screen = user;
		if (state_cbs.initpen)
			(*state_cbs.initpen)(state->screen);
	} else {
		state->screen = NULL;
	}
}

private int
vterm_state_set_termprop(VState* state, VTermProp prop, VTermValue* val) {
	//Only store the new value of the property if usercode said it was happy.
	//This is especially important for altscreen switching
	if (!(settermprop(prop, val, state->screen)))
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
			VRect rect = {0, 0, 0, 0};
			rect.endRow = state->rows;
			rect.endCol = state->cols;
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
vterm_state_focus_in(VState *state) {
	if (state->mode.report_focus)
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "I");
}

private void
vterm_state_focus_out(VState *state) {
	if (state->mode.report_focus)
		vterm_push_output_sprintf_ctrl(state->vt, C1_CSI, "O");
}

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
	Boole vterm_size_changed;

	int isNormalMode; //true: Terminal-Normal mode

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

	VTermPos cursorPos;
	Boole tl_cursor_visible;
	int tl_cursor_blink;
	int tl_cursor_shape;  //1: block, 2: underline, 3: bar
	Byte* tl_cursor_color; //NULL or allocated

	int tl_using_altscreen;
	ArrayList oscBuilder;       //incomplete OSC string
};

#define TMODE_ONCE 1       //CTRL-\ CTRL-N used
#define TMODE_LOOP 2       //CTRL-W N used


#define MAX_ROW 999999       //used for dirtyRowEnd to update all rows
#define KEY_BUF_LEN 200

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
update_cursor(Terminal* term, int redraw) {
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

//May update the shape of the cursor.
private void
ui_cursor_shape_forced(Boole forced) {
	term_cursor_mode(forced);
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
handle_damage(VRect rect, Terminal* term) {
	term->dirtyRowStart = MIN(term->dirtyRowStart, (int)rect.startRow);
	term->dirtyRowEnd = MAX(term->dirtyRowEnd, (int)rect.endRow);
	set_dirty_snapshot(term);
	drawBookLater(term->book, UPD_SOME_VALID);
	return 1;
}

private void
term_scroll_up(Terminal* term, int startRow, int count) {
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
			deleteLinesFromPortal(po, startRow, count, false, false, clearDeco.flags);
		}
	}
}

private int
handle_moverect(VRect dest, VRect src, Terminal* term) {
	int count = src.startRow - dest.startRow;

	//Scrolling up is done much more efficiently by deleting lines instead of redrawing the text.
	//But avoid doing this multiple times, postpone until the redraw happens.
	if (dest.startCol == src.startCol
		&& dest.endCol == src.endCol
		&& dest.startRow < src.startRow
	) {
		if (dest.startRow == 0)
			term->postponedScroll += count;
		else
			term_scroll_up(term, dest.startRow, count);
	}

	term->dirtyRowStart = MIN(term->dirtyRowStart, (int)dest.startRow);
	term->dirtyRowEnd = MIN(term->dirtyRowEnd, (int)dest.endRow);
	set_dirty_snapshot(term);

	//Note sure if the scrolling will work correctly, let's do a complete redraw later.
	drawBookLater(term->book, UPD_NOT_VALID);
	return 1;
}

private int
handle_movecursor(VTermPos pos, VTermPos, Boole visible, Terminal* term){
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
handle_settermprop(VTermProp prop, VTermValue* value, Terminal* term) {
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
		uiOutFlush();
		break;

	case VTERM_PROP_CURSORBLINK:
		term->tl_cursor_blink = value->boolean;
		break;

	case VTERM_PROP_CURSORSHAPE:
		term->tl_cursor_shape = value->number;
		break;

	case VTERM_PROP_CURSORCOLOR:
		strval = copySubstr((S)value->string.str, value->string.len);
		if (!strval)
			break;
		cursor_color_copy(OUT &term->tl_cursor_color, strval);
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

//Handle a line that is pushed off the top of the screen.
private int
handle_pushline(int cols, Arr(ScreenCell) cells, Terminal* term) {
	ArrayList* scrollback;
	Boole update_buffer;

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

	if (ga_grow(scrollback, 1) == FAIL)
		return 0;

	CellDeco* p = NULL;
	int len = 0;
	int c;
	int col;
	S text;
	ScrollbackLine* line;
	ArrayList ga;
	CellDeco fillDeco = term->cellDeco;

	//do not store empty cells at the end
	for (int i = 0; i < cols; ++i) {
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
			for (int i = 0; (c = cells[col].chars[i]) > 0 || i == 0; ++i) {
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

		S str = pp_line->sb_text;
		if (!str)
			str = u8"";
		add_scrollback_line_to_buffer(term, str, (int)STRLEN(str));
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

//Called by vterm when it cannot recognize an OSC sequence. We recognize a terminal API command
private int
parse_osc(int command, VTermStringFragment frag, void *user) {
	Terminal* term = (Terminal *)user;
	JsReader reader;
	Var tv;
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
		ListItem* item = tv.list->first;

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
	Long args[],
	int argcount,
	S,
	Byte command,
	Terminal* term
){
	//We recognize only CSI 13 t
	if (command != 't' || argcount != 1 || args[0] != 13)
		return 0; //not handled

	int x = 0;
	int y = 0;
	//When getting the portal position is not possible or it fails it results in 0/0.
	(void)uiGetPortPos(&x, &y, (Long)100);

	Portal* po;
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
	int len = eeSnprintf(buf, 100, "\x1b[3;%d;%dt", x, y);
	channel_send(motJobGetChannel(term->job), get_tty_part(term), buf, len, NULL);
	return 1;
}

//Use Eegl's allocation functions for vterm so profiling works.
private void *
vterm_malloc(Unt size) {
	//make sure that the length is not zero
	return allocZeroed(size == 0 ? 1L : size);
}

//Create a new vterm and initialize it. Return FAIL when out of memory.
private int
create_vterm(Terminal* term, int rows, int cols) {
	VTerm* vterm = vterm_new_with_allocator(rows, cols);
	term->vterm = vterm;

	//Allocate screen and state here, so we can bail out if that fails.
	VState* state = vterm_obtain_state(vterm);
	VScreen* screen = vterm_obtain_screen(vterm);
	if (!state || !screen) {
		vterm_free(vterm);
		return FAIL;
	}

	stateSetDefaultColors(state, term->cellDeco.fg, term->cellDeco.bg);

	//Required to initialize most things.
	vterm_screen_reset(screen);

	//Allow using alternate screen.
	vterm_screen_enable_altscreen(screen, 1);

	//Do not use a blinking cursor. In an xterm this causes the cursor to blink if it's blinking in
	//the xterm. For Portals we respect the system wide setting.
	VTermValue value;
	value.boolean = 0;
	vterm_state_set_termprop(state, VTERM_PROP_CURSORBLINK, &value);
	state->fbdata = term;

	return OK;
}

private void
dump_term_color(FILE* fd, VTermColor color) {
	fprintf(fd, "%d", color + 1);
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

		//We're going to loop around again, find out for how Long
		if (msec > 0) {
			//Compute remaining wait time.
			msec = start_msec - motElapsedMs(start);
			if (msec <= 0)
				break;   //waited Long enough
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
//  S name;
//  Arr(S) aliases;
//
//  Byte bools[NCONTAINERS(unibi_boolean_end_ - unibi_boolean_begin_ - 1, CHAR_BIT)];
//  Unt nums[unibi_numeric_end_ - unibi_numeric_begin_ - 1];
//  S strs[unibi_string_end_ - unibi_string_begin_ - 1];
//  char *alloc;
//
//  LBoole ext_bools;
//  LUnt ext_nums;
//  LS ext_strs;
//  LS ext_names;
//  char *ext_alloc;
//};
//
//private Short
//get_ushort16(Arr(char) p) {
//  Arr(Byte) q = (Arr(Byte))p;
//  return q[0] + q[1] * 256; //little-endian
//}
//
//private Short
//get_short16(char *p) {
//  Short n = get_ushort16(p);
//  return n <= MAX15BITS ? n : 0xFFFF;
//}
//
//private Unt
//get_uint32(Arr(char) p) {
//  Arr(Byte) q = (Arr(Byte))p;
//  return q[0] + q[1] * 256u + q[2] * 256u * 256u + q[3] * 256u * 256u * 256u; //little-endian
//}
//
//private int
//get_int32(Arr(char) p) {
//  Unt n = get_uint32(p);
//  return n <= MAX31BITS ? (int)n : -1;
//}
//
//private void
//fill_1(int *p, Unt n) {
//  while (n--) {
//     *p++ = -1;
//  }
//}
//
//private void
//fill_null(char **p, Unt n) {
//   while (n--) {
//       *p++ = NULL;
//   }
//}
//
//static const char *off_of(const char *p, Unt n, short i) {
//   return i < 0 || (Unt)i >= n ? NULL : p + i;
//}
//
//
//private RawTerminfo *
//unibi_from_mem(char *p, Unt n) {
//  RawTerminfo *t = NULL;
//  Short magic, namlen, boollen, numlen, strslen, tablsz;
//  char *strp, *namp;
//
//  FAIL_IF(n < 12, EFAULT);
//
//  magic   = get_ushort16(p + 0);
//  FAIL_IF(magic != MAGIC_16BIT && magic != MAGIC_32BIT, EINVAL);
//  Unt numsize = magic == MAGIC_16BIT ? 2 : 4;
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
//  Unt namco = mcount(p, namlen, '|') + 1;
//
//  if (!(t = malloc(sizeof *t))) {
//     return NULL;
//  }
//  {
//     void *mem = malloc(namco * sizeof *t->aliases + tablsz + namlen + 1);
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
//     Unt k = 0;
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
//  create_LBoole(init)(&t->ext_bools);
//  create_LUnt(init)(&t->ext_nums);
//  create_LS(init)(&t->ext_strs);
//  t->ext_names = create_LS(init);
//  t->ext_alloc = NULL;
//
//  DEL_FAIL_IF(n < boollen, EFAULT, t);
//  memset(t->bools, 0, sizeof t->bools);
//  for (Unt i = 0; i < boollen && i / CHAR_BIT < COUNTOF(t->bools); i++) {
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
//  for (Unt i = 0; i < numlen && i < COUNTOF(t->nums); i++) {
//     if (numsize == 2) {
//        t->nums[i] = get_short16(p + i * 2);
//     } else {
//        t->nums[i] = get_uint32(p + i * 4);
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
//     Unt extalllen;
//
//     Short extboollen = get_ushort16(p + 0);
//     Short extnumlen  = get_ushort16(p + 2);
//     Short extstrslen = get_ushort16(p + 4);
//     Short extofflen  = get_ushort16(p + 6);
//     Short exttablsz  = get_ushort16(p + 8);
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
//           Arr(char) ext_alloc2;
//           Unt tblsz2;
//           const char *const tbl1 = p + extstrslen * 2 + extalllen * 2;
//           Unt s_max = 0, s_sum = 0;
//
//           for (Unt i = 0; i < extstrslen; i++) {
//              Short v = get_short16(p + i * 2);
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
	uiSetWindowSize(width, height, false);   //may change visibleRowsG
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
private void
getlinecol(Arr(Long) cols, Arr(Long) rows) {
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
	if (termName && termName[0] == ZERO)
		termName = null;       //empty name is equal to no name

	if (!termName)
		termName = mch_getenv(u8"TERM");
	if (!termName || termName[0] == ZERO)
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

//out_char(c): put a byte into the output buffer. Flush it if it becomes full.
//This should not be used for outputting text on the screen (use functions
//like msg_puts() and screen_putchar() for that).
pub void
out_char(Unt c) {
	if (c == '\n')   //turn LF into CR-LF (CRMOD doesn't seem to do this)
		out_char('\r');

	outBufP[outPosP++] = c;

	//For testing we flush each time.
	if (outPosP >= OUT_SIZE || p_wd)
		uiOutFlush();
}

//Output "c" like out_char(), but don't flush when p_wd is set.
private int
out_char_nf(Unt c) {
	outBufP[outPosP++] = c;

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

	for (S p = s; p[0] != ZERO; ++p)
		out_char_nf(p[0]);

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
	if (!s || s[0] == ZERO)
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
private void
termMoveCursor(int row, int col) {
	OUT_STR(TGOTO(termCodesG[KS_CM], col, row));
}

private void
term_cursor_right(int i) {
	OUT_STR(TGOTO(termCodesG[KS_CRI], 0, i));
}

private void
term_append_lines(int line_count) {
	OUT_STR(TGOTO(termCodesG[KS_CAL], 0, line_count));
}

private void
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
	return termInputModeG == TMODE_RAW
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

private void
termApplyFgColor(Byte n) {
	OUT_STR(TGOTO("\033[38;5;%dm", 0, n));
}

private void
termApplyBgColor(Byte n) {
	OUT_STR(TGOTO("\033[48;5;%dm", 0, n));
}

private void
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

//Check if the new shell size is valid, correct it if it's too small or way too big.
pub void
uiCheckWindowSize(void) {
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
uiNewWindowSize(void) {
	static int old_Rows = 0;
	static int old_Columns = 0;
	static int old_coloff = 0;

	if (old_Columns != COLUMNS_WITHOUT_TPL() || old_coloff != tabpanel_leftcol()) {
		old_Columns = COLUMNS_WITHOUT_TPL();
		old_coloff = tabpanel_leftcol();
		portNewColumns();
	}
	if (old_Rows != visibleRowsG) {
		old_Rows = visibleRowsG;
		portNewRows();   //update window sizes
	}
}

//Call this function when the Eegl shell has been resized in any way.
//Will obtain the current size and redraw (also when size didn't change).
pub void
shell_resized(void){
	uiSetWindowSize(0, 0, false);
}

//Check if the shell size changed. Handle a resize. When the size didn't change, nothing happens
pub void
shell_resized_check(void) {
	int old_Rows = visibleRowsG;
	int old_Columns = visibleColsG;

	if (isExitingG)
		return;

	(void)uiGetWindowSize();
	uiCheckWindowSize();
	if (old_Rows != visibleRowsG || old_Columns != visibleColsG)
		shell_resized();
}

//Set size of the Eegl shell.
//If 'mustset' is true, we must set visibleRowsG and Columns, do not get the real
//window size (this is used for the :win command).
//If 'mustset' is false, we may try to get the real window size and if
//it fails use 'width' and 'height'.
private void
setWindowSizeInner(int width, int height, Boole mustset) {
	if (updatingScreenG)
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
		uiCheckWindowSize();
		setWindowSizeImpl();
	} else
		uiCheckWindowSize();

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
		//- While at the "more" prompt or executing an external command, don't
		// redraw, but position the cursor.
		//- While editing the command line, only redraw that.
		//- Otherwise, redraw right now, and position the cursor.
		//Always need to call drawUpdateScreen() or drawAllocScreen(), to make
		//sure internal data structures of draw.c are correct!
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
uiSetWindowSize(int width, int height, Boole mustset) {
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
		setWindowSizeInner(width, height, mustset);
		busy = false;
	}
}

//Output termCodesG[KS_CTE], the t_TE termcap entry, and handle expected effects.
//The code possibly disables modifyOtherKeys and the Kitty keyboard protocol.
private void
stopRawMode(void) {
	out_str(termCodesG[KS_CTE]);

	//The seenModifyOtherKeys flag is not reset here. We do expect t_TE to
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
		|| (p = find_termcode(u8"Pu8")) == NULL || p[0] == ZERO
		|| (p = find_termcode(u8"PE")) == NULL || p[0] == ZERO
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

	//When returning after calling a shell termInputMode is TMODE_UNKNOWN, set the terminal to
	//raw mode,
	//even though we think it already is, because the shell program may have reset the terminal
	//mode. When we think the terminal is normal, don't try to set it to normal again, because
	//that causes problems (logout!) on some machines.
	if (tmode != termInputModeG) {
		//May need to check for termCodesG[KS_CRV] response and recognizedTermcodesP, it
		//doesn't work in Cooked mode, an external program may get them.
		if (tmode != TMODE_RAW && termrequest_any_pending())
			(void)vpeekc_nomap();
		handleUnansweredRequests();
		if (tmode != TMODE_RAW)
			mch_setmouse(false);   //switch mouse off

		//Disable bracketed paste and modifyOtherKeys in cooked mode.
		//Avoid doing this too often, on some terminals the codes are not handled properly.
		if (isAlternateScreenG && tmode != TMODE_SLEEP && termInputModeG != TMODE_SLEEP) {
			MAY_WANT_TO_LOG_THIS;

			if (tmode != TMODE_RAW) {
				out_str(termCodesG[KS_CBD]); //stop bracketed mode
				stopRawMode();   //possibly disables modifyOtherKeys
			} else {
				out_str_t_BE();   //enable bracketed paste mode (should be before mch_termSetMode().
				out_str_t_TI();   //possibly enables modifyOtherKeys
			}
		}
		uiOutFlush();
		mch_termSetMode(tmode);   //machine specific function
		termInputModeG = tmode;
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
		stopRawMode();      //probably disables the kitty keyboard protocol

	out_str(termCodesG[KS_TE]);  //close alternate screen
	cursor_on();    //just in case it is still off
	stopRawMode(); //stop "raw" mode, modifyOtherKeys and Kitty keyboard protocol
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
private void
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

private void
term_cursor_color(S color) {
	if (!termCodesG[KS_CSC])
		return;

	out_str(termCodesG[KS_CSC]);      //set cursor color start
	out_str_nf(color);
	out_str(termCodesG[KS_CEC]);      //set cursor color end
	uiOutFlush();
}

private int
blink_state_is_inverted(void) {
	return cursorBlinkingRequestS.progress == STATUS_GOT
		&& cursorStyleRequestS.progress == STATUS_GOT
		&& initial_cursor_blink != initial_cursor_shape_blink;
}

//"shape": 1 = block, 2 = underline, 3 = vertical bar
private void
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

//Set scrolling region for portal 'wp'. The region starts 'off' lines from the start of the portal.
//Also set the vertical scroll region for a vertically split window. Always the full width of the
//portal, excluding the vertical separator.
private void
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
					&& (j = endsInStar(
							(Text){recognizedTermcodesP[i].code, recognizedTermcodesP[i].len})
						) > 0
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
	int trail,
	int csi_len,
	int offset,
	NULLABLE OUT Text buffer,
	int* bufLen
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
	//with @r commands typeBufG.c[] can become very Long. This is used often, KEEP IT FAST!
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
private int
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

private void
mch_termSetMode(TermInputMode tmode) {
	static Boole first = true;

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
	int n = 10;

	//A signal may cause tcsetattr() to fail (e.g., SIGCONT).  Retry a few times.
	while (tcsetattr(read_cmd_fd, TCSANOW, &tnew) == -1 && errno == EINTR && n > 0)
		--n;
	}
	mchTermInputModeG = tmode;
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
//{{{codes and special chars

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

typedef struct {
	Boole enabled;    //is this entry available?
	Unt key;          //special key code or ascii value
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
	//NOTE: When adding a Long name update MAX_KEY_NAME_LEN.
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
	int i;
	int slen;
	int key;
	Unt dlen = 0;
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
	while (src[0] != ZERO) {
		//check for special key codes, like "<C-S-LeftMouse>"
		if ((flags & REPTERM_DO_LT) != 0 || STRNCMP(src, "<lt>", 4) != 0) {
			//Change <SID>Func to K_SNR <script-nr> _Func.  This name is used
			//for script-local user functions.
			//(room: 5 * 6 = 30 bytes; needed: 3 + <nr> + 1 <= 14)
			//Also change <SID>name.Func to K_SNR <import-script-nr> _Func.
			//Only if "name" is recognized as an import.
			if (STRNICMP(src, "<SID>", 5) == 0) {
				if (sid_arg < 0 || (sid_arg == 0 && scriptPosG.sid <= 0))
					emsg(_(e_using_sid_not_in_script_context));
				else {
					Long sid = sid_arg != 0 ? sid_arg : scriptPosG.sid;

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
				if ((flags & REPTERM_FROM_PART) != 0)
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
	if ((*modifiers & (MOD_MASK_SHIFT | MOD_MASK_CTRL)) == 0)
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

//Show all recognizedTermcodesP (for ";get termcap")
//This code looks a lot like showoptions(), but is different. "flags" can have OPT_ONECOLUMN.
pub void
show_termcodes(Unt flags) {
	int col;
	int item_count;
	int run;
	int rows;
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
	//3. display the Long items (remaining strings)
	//When "flags" has OPT_ONECOLUMN do everything in 3.
	for (run = (flags & OPT_ONECOLUMN) ? 3 : 1; run <= 3 && !gotInterruptG; ++run) {
		//collect the items in items[]
		item_count = 0;
		for (Unt i = 0; i < recognizedLen; i++) {
			len = show_one_termcode(
				recognizedTermcodesP[i].name, recognizedTermcodesP[i].code, false
			);
			if ((flags & OPT_ONECOLUMN) != 0
					|| (len <= INC3 - GAP
						? run == 1
						: (len <= INC2 - GAP
							? run == 2
							: run == 3)
					)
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
		for (int row = 0; row < rows && !gotInterruptG; ++row) {
			msg_putchar('\n');         //go to next line
			if (gotInterruptG)         //'q' typed in more
				break;
			col = 0;
			for (int i = row; i < item_count; i += rows) {
				msgColG = col;         //make columns
				show_one_termcode(
					recognizedTermcodesP[items[i]].name, recognizedTermcodesP[items[i]].code, true
				);
				if (run == 2)
					col += INC2;
				else
					col += INC3;
			}
			uiOutFlush();
			uiBreakcheck();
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
	Unt table_idx = termFindSpecialKey_in_table(c);

	//When not a known special key, and not a printable character, try to extract modifiers.
	if (c > 0 && mb_char2len(c) == 1) {
		if (table_idx == UNT && (!isCharPrintable(c) || (c & 0x7f) == ' ') && (c & 0x80)) {
			c &= 0x7f;
			modifiers |= MOD_MASK_ALT;
			//try again, to find the un-alted key in the special key table
			table_idx = termFindSpecialKey_in_table(c);
		}
		if (table_idx == UNT && !isCharPrintable(c) && c < ' ') {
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

	if (table_idx == UNT) {//unknown special key, may output t_xx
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
//terminal itself. We get them one by one to avoid a very Long response string.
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
	Byte name[4];
	Byte str[XT_LEN];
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
	++allowKeysG;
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
	--allowKeysG;
}

//Try to include modifiers in the key.
//Changes "Shift-a" to 'A', "Alt-A" to 0xc0, etc.
//When "simplify" is false don't do Ctrl and Alt.
//When "simplify" is true and Ctrl or Alt is removed from modifiers set
//"didSimplify" when it's not NULL.
private int
extractModifiers(Unt key, OUT Unt* modifiers, Boole doSimplify, OUT Boole* didSimplify) {
	if ((*modifiers & MOD_MASK_SHIFT) != 0 && ASCII_ISALPHA(key)) {
		key = TOUPPER_ASC(key);
		//With <C-S-a> we keep the shift modifier. But with <S-a>, <A-S-a> and <S-A> we don't
		if (doSimplify || *modifiers == MOD_MASK_SHIFT
				|| *modifiers == (MOD_MASK_SHIFT | MOD_MASK_ALT)
				|| *modifiers == (MOD_MASK_SHIFT | MOD_MASK_META)
		)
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
	int l;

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
//Also, unless noReduceKeysG is set then <C-H> and <C-h> mean the same thing, use "H".
//Return the possibly adjusted key.
private int
may_adjust_key_for_ctrl(int modifiers, Unt key) {
	if ((modifiers & MOD_MASK_CTRL) == 0)
		return key;

	if (ASCII_ISALPHA(key)) {
		return noReduceKeysG == 0 ? TOUPPER_ASC(key) : key;
	}
	if (key == '2')
		return '@';
	if (key == '6')
		return '^';
	if (key == '-')
		return '_';

	//On a Belgian keyboard AltGr $ is ']', on other keyboards '$' can only be
	//obtained with Shift. Assume that '$' without shift implies a Belgian
	//keyboard, where CTRL-$ means CTRL-].
	//if (key == '$' && (modifiers & MOD_MASK_SHIFT) == 0)
	//	return ']';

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
				|| modifiers == (MOD_MASK_SHIFT | MOD_MASK_META)
		)
		&& ((key >= '!' && key <= '/')
				|| (key >= ':' && key <= 'Z')
				|| eeIsDigit(key)
				|| (key >= '[' && key <= '`')
				|| (key >= '{' && key <= '~')
			)
	)
		return modifiers & ~MOD_MASK_SHIFT;

	if (modifiers == (MOD_MASK_SHIFT | MOD_MASK_CTRL)
			&& (key == '{' || key == '}' || key == '|')
	)
		return modifiers & ~MOD_MASK_SHIFT;

	return modifiers;
}

//Try to find key "c" in the special key table. Return the index when found, -1 when not found.
pub int
termFindSpecialKey_in_table(Unt c) {
	for (Unt i = 0; i < (int)ARRAY_LENGTH(keyNamesTable); i++) {
		if (c == keyNamesTable[i].key && !keyNamesTable[i].is_alt)
			return keyNamesTable[i].enabled ? i : UNT;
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

//Copyright (c) 1993 Juergen Weigert (jnweiger@immd4.informatik.uni-erlangen.de) Michael
//Schroeder (mlschroe@immd4.informatik.uni-erlangen.de) Copyright (c) 1987 Oliver Laumann
//
//This program is free software; you can redistribute it and/or modify it under the terms of the
//GNU General Public License as published by the Free Software Foundation; either version 2, or
//(at your option) any later version.
//
//This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
//without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
//the GNU General Public License for more details.
//
//You should have received a copy of the GNU General Public License along with this program (see
//the file COPYING); if not, write to the Free Software Foundation, Inc., 59 Temple Place -
//Suite 330, Boston, MA  02111-1307, USA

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

//Functions that handle the user interface.
//1. Keyboard input stuff, and a bit of windowing stuff.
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

//Function passed to incharLoop() to handle window resizing.
//If "check_only" is true: Return whether there was a resize.
//If "check_only" is false: Deal with the window resized.
private int
windowResizer(int check_only) {
	if (check_only)
		return doResizeG;
	while (doResizeG) {
		lo("calling handleShellResize() in windowResizer()");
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
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
) {
	return incharLoop(OUT buf, maxlen, wtime, changeCnt, &waitForChar, &windowResizer);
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
ui_inchar(OUT S buf, int maxlen, Long wtime, int changeCnt){
	int retval = 0;

	//If we are going to wait for some time or block...
	if (wtime == -1 || wtime > 100L) {
		//... allow signals to kill us.
		(void)eeHandleSignal(SIGNAL_UNBLOCK);

		//... there is no need for CTRL-C to interrupt something, don't let
		//it set gotInterruptG when it was mapped.
		if ((mapped_ctrl_c | curBook->mappedCtrlC) & get_real_state())
			isCtrlCInterruptG = false;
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

	isCtrlCInterruptG = true;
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
incharLoop(
	OUT S buf,
	int maxlen,
	Long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt,
	WaitFn wait_func,
	int (*resizeFn)(int check_only)
){
	Boole interrupted = false;
	int did_call_wait_func = false;
	int did_start_blocking = false;
	Long wait_time;
	Long elapsed_time = 0;
	Elapsed start;
	timespec_get(OUT &start, TIME_UTC);

	//repeat until we got a character or waited Long enough
	for (;;) {
		//Check if portal changed size while we were busy, perhaps the ":set
		//columns=99" command was used.
		if (resizeFn)
			resizeFn(false);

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

			int len = read_from_input_buf(buf, (Long)maxlen);
			if (len > 0) { //here we get raw keyboard input
				return len;
			}
			continue;
		}
		//Timed out or interrupted with no character available.

		//estimate the elapsed time
		elapsed_time += wait_time;

		if ((resizeFn && resizeFn(true))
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
waitForChar(Long msec, OUT Boole* interrupted, Boole ignore_input) {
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
	uiCheckWindowSize();
	return retval;
}

pub void
uiBreakcheck(void) {
	uiBreakcheck_force(false);
}

//When "force" is true also check when the terminal is not in raw mode.
//This is useful to read input on channels.
pub void
uiBreakcheck_force(Boole force) {
	static Boole recursive = false;
	int save_updatingScreenG = updatingScreenG;

	//We could be called recursively if stderr is redirected, calling
	//fill_input_buf() calls termSetMode() when stdin isn't a tty.  termSetMode()
	//calls vgetorpeek() which calls uiBreakcheck() again.
	if (recursive)
		return;
	recursive = true;

	//We do not want gui_resize_shell() to redraw the screen here.
	++updatingScreenG;

	motBreakCheck(force);

	if (save_updatingScreenG)
		updatingScreenG = true;
	else
		updatingScreenG = false;

	recursive = false;
}

//////////////////////////////////////////////////////////////////////////////
//Functions that handle the input buffer.
//
//The input characters are buffered to be able to check for a CTRL-C. This should be done with
//signals, but I don't know how to do that in a portable way for a tty in RAW mode.
//
//For the client-server code in the console the received keys are put in the input buffer.


//Internal typeahead buffer. Includes extra space for Long key code descriptions which would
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
	ArrayList* gap = (ArrayList *)p;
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
read_from_input_buf(S buf, Long maxlen) {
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
			TermInputMode m = termInputModeG;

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
			if (isCtrlCInterruptG
			&& ((len >= 10
						&& (STRNCMP(inbuf + inbufcount, "\033[27;5;99~", 10) == 0
							|| STRNCMP(inbuf + inbufcount, "\033[27;5;67~", 10) == 0
						)
					)
					|| (len >= 7
						&& (STRNCMP(inbuf + inbufcount, "\033[99;5u", 7) == 0
							|| STRNCMP(inbuf + inbufcount, "\033[67;5u", 7) == 0
							)
					)
				)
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
uiCursorShape(void) {
	ui_cursor_shape_forced(false);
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

//Try to set the window size to visibleRowsG and visibleColsG.
//Set the size of the Eegl term window according to visibleRowsG and visibleColsG, if possible.
//If this is not possible, adjust visibleRowsG and visibleColsG.
private void
setWindowSizeImpl(void) {
	if (*termCodesG[KS_CWS] != ZERO) {
		//NOTE: if you get an error here that term_set_winsize() is undefined, check the output of
		//configure. It could probably not find a ncurses, termcap or termlib library.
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
	Long rows = 0;
	Long columns = 0;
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

	//4. If all else fails, use the old values
	if (columns <= 0 || rows <= 0)
		return FAIL;

	visibleRowsG = rows;
	visibleColsG = columns;
	clampScreenSize();
	return OK;
}

//}}}
//{{{drawing
//{{{low level

//Flag for each line whether it wraps to the next line.
//private Arr(Boole) wrapP = null;   //line wraps to next line
private int isScreenClearedP = false;   //has screen been cleared? yes/no/maybe
private Boole avoidLineInsertionS = false; //don't insert lines
private int rulerColP;      //column for ruler

//Flag that is set when drawing for a callback, not from the main command loop.
private int redrawingForCallbackP INIT(= 0);

private Draw mP;
private Draw stagingP;

//The characters that are currently on the screen are kept in glif[]. It is a single
//block of characters, the size of the screen plus one line. The decorations for those
//characters are kept in ScreenDecosG[]. The virtual column in the line is kept in columnP[].


//Lower level code for displaying on the screen.
//One screen line to be displayed. Points into glifP.
//private S currScreenLineP = null;

//private Arr(Unt) composingP;

//Using Unicode characters, the character in composingP[] contains the Unicode for
//the character at this position, or ZERO when the character in glifP[] is to be
//used (ASCII char). The composing characters are to be drawn on top of the original character.
//ScreenLinesC[0][off] is only to be used when composingP[off] != 0.
private Arr(Unt) composedP;   //decoded UTF-8 characters

//The decorations that are actually active for writing to the screen.
private Decoration activeDecoP;
private Decoration defaultDecoP;

//Ugly global: overrule decoration used by charToScreen()
private VTermDeco screen_charDeco = DECO_NONE;


//used for @hlsearch hilite matching
private Match screenSearchP;
private Boole need_highlight_changed = true;


pub void
drawInit() {
	defaultDecoP = getFullDecoration(0);
	activeDecoP = defaultDecoP;
}

//Call fillRowsWithTwoChars() with a column offset. Return the new offset.
private int
fillRowsWithCharsWithColumnOffset(
	Portal* po,
	int c1,
	int c2,
	int off,
	int width,
	int row,
	int endrow,
	Decoration deco
) {
	Unt nn = off + width;

	if (nn > po->width)
		nn = po->width;
	fillRowsWithTwoChars(
		po->windowRow + row, po->windowRow + endrow,
		po->windowCol + off, (int)po->windowCol + nn, c1, c2, deco
	);
	return nn;
}

private Decoration
toScreenDeco(Unt hiId) {
	Decoration deco = getFullDecoration(hiId);
	return (Decoration) {
		.hiId = hiId, .flags = deco.flags, .under = deco.under,
		.fieldPresence = deco.fieldPresence & HI_HAS_UNDER
	};
}

//Clear lines near the end of the portal and mark the unused lines with "c1". use "c2" as the
//filler character. When "draw_margin" is true then draw the sign, fold and number columns.
private void
drawVoidAtPortalEnd(
	Portal* po,
	Unt c1,
	Unt c2,
	int draw_margin,
	int row,
	int endrow,
	Short hl
){
	int n = 0;
	Decoration deco = toScreenDeco(hl);

	if (draw_margin) {
		if (po->o.signColumn)
			//draw the sign column
			n = fillRowsWithCharsWithColumnOffset(
				po, ' ', ' ', n, 2, row, endrow, getFullDecoration(HILITE_SignColumn)
			);
		//draw the number column
		n = fillRowsWithCharsWithColumnOffset(
			po, ' ', ' ', n, COL_PROLOGUE_WIDTH + 1, row, endrow, getFullDecoration(HILITE_LineNr)
		);
	}

	fillRowsWithTwoChars(
		po->windowRow + row, po->windowRow + endrow, po->windowCol + n, (int)P_ENDCOL(po), c1, c2,
		deco
	);

	normSetEmptyRowCount(po, row);
}

//Return if the composing characters at "offFrom" and "offTo" differ.
//Only to be used when composedP[offFrom] != 0.
private Boole
comp_char_differs(int offFrom, int offTo) {
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (stagingP.composing[MAX_COMBINED_SYMBOLS*offFrom + i]
				!= mP.composing[MAX_COMBINED_SYMBOLS*offTo + i]
		)
			return true;
		if (stagingP.composing[MAX_COMBINED_SYMBOLS*offFrom + i] == 0)
			return false;
	}
	return false;
}

//Check whether the given character needs redrawing:
//- the (first byte of the) character is different
//- the decorations are different
//- the character is multi-byte and the next byte is different
//- the character is two cells wide and the second cell differs.
private Boole
charNeedsRedraw(int from, int to, int cols) {
	return (cols > 0
			&& (   stagingP.glif[from] != mP.glif[to]
				 || stagingP.deco[from].flags != mP.deco[to].flags
				 || stagingP.composed[from] != mP.composed[to]
				 || (stagingP.composed[from] != 0 && comp_char_differs(from, to))
				)
	);
}

//Return true if this position has a higher level popup or this cell is
//transparent in the current popup.
private int
blocked_by_popup(int row, int col) {
	if (!popup_visible)
		return false;
	int off = row * screenLinesColsG + col;
	return popupMaskG[off] > screenZindexG || popupTransparencyG[off];
}

//Reset the hiliting. Used before clearing the screen.
pub void
resetActiveDeco(void) {
	//Use decorations that are very unlikely to appear in text
	activeDecoP.flags = DECO_BOLD | DECO_UNDERLINE | DECO_INVERSE;
}

//Return true if the character at "row" / "col" is under the popup menu and it
//will be redrawn soon or it is under another popup.
private int
skipForPopup(int row, int col) {
	//Popup portals with zindex higher than POPUPMENU_ZINDEX go on top.
	if (pum_under_menu(row, col, true) && screenZindexG <= POPUPMENU_ZINDEX)
		return true;
	if (blocked_by_popup(row, col))
		return true;
	return false;
}

//Get the character to use in a separator between vertically split portals.
//Get its decrations into "*deco".
private Unt
fillchar_vsep(OUT Decoration* deco) {
	*deco = getFullDecoration(HILITE_VertSplit);
	return (deco->flags == 0 && fillCharsG.vert == ' ') ? '|' : fillCharsG.vert;
}

//flags for flushLine()
#define SLF_POPUP    1
#define SLF_INC_VCOL 2

//Flush one "cooked" screen line to the screen, but only the characters that have actually
//changed. Handle insert/delete character. "windowPos" gives the first column of portal in the
//app window. "endcol" gives the columns where valid characters are. "clearWidth" is the width
//of the portal. It's > 0 if the rest of the line needs to be cleared, negative otherwise.
//"flags" can have bits:
//SLF_POPUP        popup portal
//SLF_INC_VCOL:    When false, use "lastVirtCol" for columnP[] of the columns to clear.
//  When true, use an increasing sequence starting from "lastVirtCol + 1" for
//  columnP[] of the columns to clear.
private void
flushLine(PosNoVirt windowPos, int endcol, int clearWidth, ColNr lastVirtCol, Unt flags){
	//Check for illegal row and col, just in case.
	if (windowPos.lnum >= visibleRowsG)
		windowPos.lnum = visibleRowsG - 1;
	if (endcol > visibleColsG)
		endcol = visibleColsG;

	Unt s = 0; //source index
	Unt t = mP.lineStart[windowPos.lnum] + windowPos.col; //target index

	//First char of a popup portal may go on top of the right half of a double-wide character.
	//Clear the left half to avoid it getting the popup portal background color.
	if (windowPos.col > 0
			&& mP.glif[t] == 0
			&& mP.composed[t - 1] != 0
			&& mb_char2cells(mP.composed[t - 1]) > 1
	){
		mP.glif[t - 1] = ' ';
		mP.composed[t - 1] = 0;
		charToScreen(t - 1, windowPos.lnum, windowPos.col - 1);
	}

	//redrawThis for next character
	Boole redrawNext = charNeedsRedraw(s, t, endcol);
	int col;
	for (col = 0; col < endcol; t++, s++, col++) {
		Boole redrawThis = redrawNext; //does character need redraw?
		redrawNext = charNeedsRedraw(s + 1, t + 1, endcol - col - 1);

		if (redrawThis && !skipForPopup(windowPos.lnum, col + windowPos.col)) {
			//Actual text drawing
			mP.glif[t] = stagingP.glif[s];
			mP.composed[t] = stagingP.composed[s];
			if (stagingP.composed[s] != 0) {
				for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
					mP.composing[MAX_COMBINED_SYMBOLS*t + i] =
						stagingP.composing[MAX_COMBINED_SYMBOLS*s + i];
				}
			}
			mP.deco[t] = stagingP.deco[s];
			charToScreen(t, windowPos.lnum, col + windowPos.col);
		}

		mP.column[t] = stagingP.column[s];
	}

	if (clearWidth <= 0)
		return;

	//blank out the rest of the line
	while (col < clearWidth
			&& mP.glif[t] == ' '
			&& mP.deco[t].flags == 0
			&& mP.composed[t] == 0
	){
		mP.column[t] = (flags & SLF_INC_VCOL) != 0 ? ++lastVirtCol : lastVirtCol;
		++t;
		++col;
	}
	if (col < clearWidth) {
		fillRowsWithTwoChars(
				windowPos.lnum, windowPos.lnum + 1, windowPos.col + col, clearWidth + windowPos.col,
				' ', ' ', defaultDecoP
		);
		while (col < clearWidth) {
			mP.column[t++] = (flags & SLF_INC_VCOL) != 0 ? ++lastVirtCol : lastVirtCol;
			++col;
		}
	}

	//portal separator
	if ((flags & SLF_POPUP) == 0) {
		//For a portal that has a right neighbor, draw the separator char
		//to the right of the portal contents. But not on top of a popup portal.
		if (windowPos.col + col < (int)firstPor->windowCol + (int)topframeG->width) {
			if (skipForPopup(windowPos.lnum, windowPos.col + col))
				return;

			Decoration deco;
			Unt c = fillchar_vsep(OUT &deco);
			if (mP.glif[t] != (Byte)c
				|| (mP.composed[t] != (c >= 0x80 ? c : 0))
				|| getDecoFlags(mP.deco[t].hiId) != deco.flags
			){
				mP.glif[t] = c;
				mP.deco[t].hiId = HILITE_VertSplit;
				mP.deco[t].flags = getDecoFlags(HILITE_VertSplit);

				if (c >= 0x80) {
					mP.composed[t] = c;
					mP.composing[MAX_COMBINED_SYMBOLS*t] = 0;
				} else
					mP.composed[t] = 0;
				charToScreen(t, windowPos.lnum, windowPos.col + col);
			}
		} else
			mP.wrap[windowPos.lnum] = false;
	}
}

//Draw the vertical separator right of portal "po" starting with line "row".
private void
drawVerticalSeparator(Portal* po, int row) {
	if (!po->vsepWidth)
		return;

	//draw the vertical separator right of this portal
	Decoration deco;
	Unt c = fillchar_vsep(OUT &deco);
	fillRowsWithTwoChars(
		po->windowRow + row, po->windowRow + po->height, P_ENDCOL(po), P_ENDCOL(po) + 1, c, ' ',
		deco
	);
}

//Return true if the status line of portal "po" is connected to the status line of the portal
//right of it. If not, then it's a vertical separator. Only call if (po->vsepWidth != 0).
pub int
stl_connected(Portal* po) {
	Frame* fr = po->frame;
	while (fr->parent) {
		if (fr->parent->layout == FR_COL) {
			if (fr->next)
				break;
		} else {
			if (fr->next)
				return true;
		}
		fr = fr->parent;
	}
	return false;
}

//Get the value to show for the language mappings, active @keymap
pub int
drawGetKeymapStr(Portal* po, OUT Text buf) {       //buffer for the result
	if (po->book->o.b_p_iminsert != B_IMODE_LMAP)
		return 0;

	Book* old_curbuf = curBook;
	Portal* old_curPor = curPor;
	Byte to_evaluate[] = "b:keymap_name";

	curBook = po->book;
	curPor = po;
	++emsg_skip;
	S p = eval_to_string(to_evaluate, false, false);
	S s = p;
	--emsg_skip;
	curBook = old_curbuf;
	curPor = old_curPor;
	if (!p || p[0] == ZERO) {
		p = u8"lang";
	}
	int plen = eeSnprintf(buf.c, buf.len, "<%s>", p);
	eeglFree(s);
	if (plen < 0 || plen + 1 > (int)buf.len) {
		buf.c[0] = ZERO;
		plen = 0;
	}

	return plen;
}

//Return the row for drawing the statusline and the ruler of portal "po".
private int
statusline_row(Portal* po) {
	if (po->frame->width == STATUS_HEIGHT && !portalIsPopup(po))
		return po->windowRow;
	return po->windowRow + po->height - 1;
}

private void
startDrawingHilite(Short hiId) {
	if (!fullScreenG)
		return;
	activeDecoP = getFullDecoration(hiId);
	Decoration fullDeco = getFullDecoration(activeDecoP.hiId);

	if ((activeDecoP.flags & DECO_BOLD) != 0 && *termCodesG[KS_MD] != ZERO)
		out_str(termCodesG[KS_MD]);
	ei ((activeDecoP.flags & DECO_BOLD) != 0 && (fullDeco.fieldPresence & HI_HAS_FG) != 0)
		//If the Normal FG color has BOLD flag and the new HL has a FG color defined, clear BOLD
		out_str(termCodesG[KS_ME]);

	if ((activeDecoP.flags & DECO_UNDERCURL) && *termCodesG[KS_UCS] != ZERO)
		out_str(termCodesG[KS_UCS]);

	if (((activeDecoP.flags & DECO_UNDERLINE) != 0
			|| ((activeDecoP.flags & DECO_UNDERCURL) != 0 && *termCodesG[KS_UCS] == ZERO))
		&& *termCodesG[KS_US] != ZERO
	) {
		out_str(termCodesG[KS_US]);
	}

	if ((activeDecoP.flags & DECO_ITALIC) && *termCodesG[KS_CZH] != ZERO)
		out_str(termCodesG[KS_CZH]);

	if ((activeDecoP.flags & DECO_INVERSE) && *termCodesG[KS_MR] != ZERO)
		out_str(termCodesG[KS_MR]);

	//Output the color or start string after bold etc., in case the bold overrides the color
	//setting
	if ((fullDeco.fieldPresence & HI_HAS_FG) != 0)
		termApplyFgColor(fullDeco.fg);
	if ((fullDeco.fieldPresence & HI_HAS_BG) != 0)
		termApplyBgColor(fullDeco.bg);
	if ((fullDeco.fieldPresence & HI_HAS_UNDER) != 0) {
		termApplyUnderColor(fullDeco.under);
	}
}

//Redraw the status line or ruler of portal "po".
private void
statusLineOrRuler(Portal* po, Boole draw_ruler) {
	static Boole busy = false;
	int col = 0;
	//There is a tiny chance that this gets called recursively: When redrawing a status line
	//triggers redrawing the ruler. Avoid trouble by forbidding recursion.
	if (busy || !po)
		return;

	Byte buf[MAXPATHL];
	busy = true;

	int row = statusline_row(po);
	Decoration deco;
	Unt fillchar = statusLineNextChar(OUT &deco, po);
	int maxwidth = po->width;
	Byte oname;
	S stl;
	if (draw_ruler) {
		stl = p_ruf ? p_ruf : u8"";
		oname = STATLINE_RULERFORMAT;
		//advance past any leading group spec - implicit in rulerColP
		if (*stl == '%') {
			if (*++stl == '-')
				stl++;
			if (atoi((char *)stl)) {
				while (ISDIGIT(*stl))
					stl++;
			}
			if (*stl++ != '(')
				stl = p_ruf;
		}
		col = rulerColP - (visibleColsG - maxwidth);
		if (col < (maxwidth + 1) / 2)
			col = (maxwidth + 1) / 2;
		maxwidth -= col;
	} else {
		oname = STATLINE_STATUSLINE;
		stl = po->o.statusLine;
	}
	col += po->windowCol;

	if (maxwidth <= 0)
		goto theend;

	//Temporarily reset @diff, we don't want a side effect from moving the cursor away and back.
	Portal* tgtPo = po ? po : curPor;
	Boole diffSaved = tgtPo->o.diff;
	tgtPo->o.diff = false;

	//Make a copy, because the statusline may include a function call that
	//might change the option value and free the memory.
	stl = copyStr(stl);

	startDrawingHilite(deco.hiId);
	int width = bookRenderStatusLine(
		tgtPo, OUT buf, sizeof(buf), stl ? stl : u8"", oname, OPT_LOCAL,
		fillchar, maxwidth
	);
	eeglFree(stl);
	tgtPo->o.diff = diffSaved;

	//Make all characters printable.
	S p = sanitizeStr(buf);
	int len;
	if (p) {
		len = eeSnprintf(buf, sizeof(buf), "%s", p);
		eeglFree(p);
	}  else
		len = (int)STRLEN(buf);

	//fill up with "fillchar"
	while (width < maxwidth && len < (int)sizeof(buf) - 1) {
		len += mb_char2bytes(fillchar, buf + len);
		++width;
	}
	buf[len] = ZERO;

	//Draw each snippet
	p = buf;
	drawTextLen(p, len, row, col, deco.flags);
	col += eeglStrNsize(p, len);

theend:
	busy = false;
}

//Output a single character directly to the screen and update glif.
pub void
screen_putchar(int c, Unt row, Unt col, char decoFlags) {
	Byte buf[MB_MAXBYTES + 1];

	buf[mb_char2bytes(c, buf)] = ZERO;
	drawText(buf, row, col, decoFlags);
}

//Convert the character at screen position "off" to a sequence of bytes.
//Include the composing characters. "buf" must at least have the length MB_MAXBYTES + 1.
//Only to be used when composedP[off] != 0. Return the produced number of bytes.
private int
utfc_char2bytes(int off, S buf) {
	int len = mb_char2bytes(composedP[off], buf);
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (mP.composing[MAX_COMBINED_SYMBOLS*off + i] == 0)
			break;
		len += mb_char2bytes(mP.composing[MAX_COMBINED_SYMBOLS*off + i], buf + len);
	}
	return len;
}


//Get a single character directly from glif into "bytes", which must
//have a size of "MB_MAXBYTES + 1".
//If "deco" is not NULL, return the character's decoration flags into "*deco".
pub void
screen_getbytes(int row, int col, Byte* bytes, OUT Byte* decoFlags) {
	//safety check
	if (!mP.glif || row >= screenLinesRowsG || col >= screenLinesColsG)
		return;

	Unt off = mP.lineStart[row] + col;
	if (decoFlags)
		*decoFlags = mP.deco[off].flags;
	bytes[0] = mP.glif[off];
	bytes[1] = ZERO;

	if (composedP[off] != 0)
		bytes[utfc_char2bytes(off, bytes)] = ZERO;
}

//Return true if composing characters for screen posn "off" differs from
//composing characters in "characterCombiner". Only to be used when composedP[off] != 0.
private Boole
screen_comp_differs(int off, Unt* characterCombiner) {
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (mP.composing[MAX_COMBINED_SYMBOLS*off + i] != (Unt)characterCombiner[i])
			return true;
		if (characterCombiner[i] == 0)
			break;
	}
	return false;
}

//Put string '*text' on the screen at position 'row' and 'col', with
//decorations 'deco', and update glif[] and deco[].
//Note: only outputs within one row, message is truncated at screen boundary!
//Note: if glif[], row and/or col is invalid, nothing is done.
pub void
drawText(S text, Unt row, Unt col, Byte decoFlags){
	drawTextLen(text, -1, row, col, decoFlags);
}

//Like drawText(), but output "text[len]".  When "len" is -1, output up to a ZERO.
pub void
drawTextLen(
	S text,
	int textlen,
	Unt row,
	int col,
	Byte decoFlagsArg
) {
	S ptr = text;
	int len = textlen;
	int mbyte_blen = 1;
	int mbyte_cells = 1;
	Unt characterCombiner[MAX_COMBINED_SYMBOLS];
	int clear_next_cell = false;
	int force_redraw_this;
	int force_redraw_next = false;
	int need_redraw;
	Byte decoFlags = decoFlagsArg;

	//Safety check. The check for negative row and column is to fix issue
	//#4102. TODO: find out why row/col could be negative.
	if (!mP.glif
			|| (int)row >= screenLinesRowsG || row == UNT
			|| (int)col >= screenLinesColsG || col < 0)
		return;
	Unt off = mP.lineStart[row] + col;

	while ((int)col < screenLinesColsG && (len < 0 || (int)(ptr - text) < len) && *ptr != ZERO) {
		Unt c = *ptr;
		//check if this is the first byte of a multibyte
		mbyte_blen = len > 0 ? utfCharLen_len(ptr, (int)((text + len) - ptr)) : utfCharLen(ptr);
		Unt u8c = len >= 0
				? utfc_ptr2char_len(ptr, characterCombiner, (int)((text + len) - ptr))
				: utfc_ptr2char(ptr, characterCombiner);
		mbyte_cells = mb_char2cells(u8c);
		if ((int)col + mbyte_cells > screenLinesColsG) {
			//Only 1 cell left, but character requires 2 cells:
			//display a '>' in the last column to avoid wrapping.
			c = '>';
			mbyte_cells = 1;
		}

		force_redraw_this = force_redraw_next;
		force_redraw_next = false;

		need_redraw = mP.glif[off] != c
			|| (mbyte_cells == 2 && mP.glif[off + 1] != 0)
			|| ((mP.composed[off] != (Unt)(c < 0x80 && characterCombiner[0] == 0 ? 0 : u8c)
					|| (mP.composed[off] != 0 && screen_comp_differs(off, characterCombiner)))
				)
			|| mP.deco[off].flags != decoFlags;

		if ((need_redraw || force_redraw_this) && !skipForPopup(row, col)) {
			//The bold trick makes a single row of pixels appear in the next character. When a bold
			//character is removed, the next character should be redrawn too.  This happens for our own
			//GUI and for some xterms.
			if (need_redraw && mP.glif[off] != ' ' && ( term_is_xterm)) {
				if ((getDecoFlags(mP.deco[off].hiId) & DECO_BOLD) != 0)
					force_redraw_next = true;
			}
			if (clear_next_cell)
				clear_next_cell = false;

			mP.glif[off] = c;
			mP.deco[off].flags = decoFlags;
			mP.deco[off].hiId = 0;
			mP.column[off] = -1;
			if (c < 0x80 && characterCombiner[0] == 0)
				mP.composed[off] = 0;
			else {
				mP.composed[off] = u8c;
				for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
					mP.composing[MAX_COMBINED_SYMBOLS*off + i] = characterCombiner[i];
					if (characterCombiner[i] == 0)
						break;
				}
			}
			if (mbyte_cells == 2) {
				mP.glif[off + 1] = 0;
				mP.deco[off + 1].flags = decoFlags;
				mP.deco[off + 1].hiId = 0;
				mP.column[off + 1] = -1;
			}
			charToScreen(off, row, col);
		}
		off += mbyte_cells;
		col += mbyte_cells;
		ptr += mbyte_blen;
		if (clear_next_cell) {
			//This only happens at the end, display one space next. Keep the decorations from before
			ptr = u8" ";
			len = -1;
			decoFlags = mP.deco[off].flags;
		}
	}

	//If we detected the next character needs to be redrawn, but the text
	//doesn't extend up to there, update the character here.
	if (force_redraw_next && (int)col < screenLinesColsG && !skipForPopup(row, col)) {
		charToScreen(off, row, col);
	}
}

//Prepare for @hlsearch hiliting.
private void
start_search_hl(void) {
	if (!p_hls || hiliteSearchG)
		return;

	end_search_hl();  //just in case it wasn't called before
	last_pat_prog(&screenSearchP.rm);
	screenSearchP.extra = OVERLAY_DECO_INVERT;
}

//Clean up for @hlsearch hiliting.
pub void
end_search_hl(void) {
	if (!screenSearchP.rm.regprog)
		return;

	eeRegFree(screenSearchP.rm.regprog);
	screenSearchP.rm.regprog = NULL;
}

pub void
drawStopHilite(void) {
	if (activeDecoP.hiId == HILITE_NULL) {
		return;
	}

	Boole do_ME = false;       //output KS_ME code

	//Often all ending-codes are equal to KS_ME. Avoid outputting the same sequence several times
	int is_under = (activeDecoP.flags & (DECO_UNDERCURL));
	if (is_under && *termCodesG[KS_UCE] != ZERO) {
		if (STRCMP(termCodesG[KS_UCE], termCodesG[KS_ME]) == 0)
			do_ME = true;
		else
			out_str(termCodesG[KS_UCE]);
	}
	if ((activeDecoP.flags & DECO_UNDERLINE) != 0 || (is_under && *termCodesG[KS_UCE] == ZERO)) {
		if (STRCMP(termCodesG[KS_UE], termCodesG[KS_ME]) == 0)
			do_ME = true;
		else {
			out_str(termCodesG[KS_UE]);

		}
	}
	if ((activeDecoP.flags & DECO_ITALIC) != 0) {
		if (STRCMP(termCodesG[KS_CZR], termCodesG[KS_ME]) == 0)
			do_ME = true;
		else
			out_str(termCodesG[KS_CZR]);
	}
	if (do_ME || (activeDecoP.flags & (DECO_BOLD | DECO_INVERSE)) != 0)
		out_str(termCodesG[KS_ME]);

	termApplyFgColor(defaultFgColorG);
	termApplyBgColor(defaultBgColorG);
	activeDecoP = defaultDecoP;
}

//Reset the colors for a cterm. Used when leaving Eegl. The machine-specific code may override
//this again.
pub void
reset_cterm_colors(void) {
	//set Normal cterm colors
	out_str(termCodesG[KS_OP]);
	activeDecoP.hiId = 0;
	if (currentlyBoldG) {
		out_str(termCodesG[KS_ME]);
	}
}

//Put character glif["off"] on the screen at position "row" and "col",
//using the decorations from deco["off"].
private void
charToScreen(Unt off, int row, int col) {
	//Check for illegal values, just in case (could happen just after resizing)
	if (row >= screenLinesRowsG || col >= screenLinesColsG)
		return;

	//Outputting a character in the last cell on the screen may scroll the screen up. Only do it
	//when the "xn" termcap property is set, otherwise mark the character invalid (update it when
	//scrolled up).
	if (*termCodesG[KS_XN] == ZERO && row == screenLinesRowsG - 1 && col == screenLinesColsG - 1) {
		mP.deco[off].flags = 0;
		mP.column[off] = -1;
		return;
	}

	//Stop hiliting first, so it's easier to move the cursor.
	Short hiId;
	if (screen_charDeco != DECO_NONE)
		hiId = screen_charDeco;
	else
		hiId = mP.deco[off].hiId;
	if (activeDecoP.hiId != hiId)
		drawStopHilite();

	drawMoveCursor(row, col);

	if (activeDecoP.hiId != hiId)
		startDrawingHilite(hiId);

	if (composedP[off] != 0) {
		Byte buf[MB_MAXBYTES + 1];
		if (utf_ambiguous_width(composedP[off])) {
			//not sure where the cursor is after drawing the ambiguous width character
			screenCursColG = 9999;
		} ei (mb_char2cells(composedP[off]) > 1)
			++screenCursColG;

		//Convert the UTF-8 character to bytes and write it.
		buf[utfc_char2bytes(off, buf)] = ZERO;
		out_str(buf);
	} else {
		out_char(mP.glif[off]);
	}
	screenCursColG++;
}

//Draw a rectangle of the screen, inverted when "invert" is true.
//This uses the contents of glif[] and doesn't change it.
private void
screen_draw_rectangle(int row, int col, int height, int width, Boole invert) {
	if (!mP.glif)
		return;

	if (invert)
		screen_charDeco = DECO_INVERSE;
	for (int r = row; r < row + height; ++r) {
		int off = mP.lineStart[r];
		for (int c = col; c < col + width; ++c) {
			if (!skipForPopup(r, c))
				charToScreen(off + c, r, c);
		}
	}
	screen_charDeco = DECO_NONE;
}

//Redraw the characters for a vertically split portal
private void
redraw_block(int row, int end, Portal* po) {
	int col;
	int width;
	if (!po) {
		col = firstPor->windowCol;
		width = topframeG->width;
	} else {
		col = po->windowCol;
		width = po->width;
	}
	screen_draw_rectangle(row, col, end - row, width, false);
}

private void
space_to_screenline(int off, Byte decoFlags) {
	mP.glif[off] = ' ';
	mP.deco[off].flags = decoFlags;
	mP.column[off] = -1;
	mP.composed[off] = 0;
}

//Fill the screen from "start_row" to "end_row" (exclusive), from "start_col" to "end_col"
//(exclusive) with character "c1" in first column followed by "c2" in the other columns.
//Use decorations "decoFlags".
pub void
fillRowsWithTwoChars(
	Unt start_row,
	Unt end_row,
	Unt start_col,
	Unt end_col,
	Unt c1,
	Unt c2,
	Decoration deco
){
	Unt col;
	int off;
	int end_off;
	int c;
	int force_next = false;

	if ((int)end_row > screenLinesRowsG)      //safety check
		end_row = screenLinesRowsG;
	if ((int)end_col > screenLinesColsG)   //safety check
		end_col = screenLinesColsG;
	if (!mP.glif || start_row >= end_row || start_col >= end_col)
		return;

	//it's a "normal" terminal when not in a cterm
	for (Unt row = start_row; row < end_row; ++row) {
		//Try to use delete-line termcap code, when no decorations or in a "normal" terminal, where
		//a bold/italic space is just a space.
		Boole did_delete = false;
		if (c2 == ' '
			&& end_col == visibleColsG
			&& can_clear(termCodesG[KS_CE])
			&& (deco.flags == 0)
		){
			//check if we really need to clear something
			col = start_col;
			if (c1 != ' ')         //don't clear first char
				++col;

			off = mP.lineStart[row] + col;
			end_off = mP.lineStart[row] + end_col;

			//skip blanks (used often, keep it fast!)
			while (off < end_off && mP.glif[off] == ' '
					&& mP.deco[off].flags == 0 && mP.composed[off] == 0
			) {
				++off;
			}
			if (off < end_off) {         //something to be cleared
				col = off - mP.lineStart[row];
				drawStopHilite();
				termMoveCursor(row, col); //clear rest of this screen line
				out_str(termCodesG[KS_CE]);
				drawResetCursorPosition();           //don't know where cursor is now
				col = end_col - col;
				while (col--) {           //clear chars in mP.glif
					space_to_screenline(off, 0);
					++off;
				}
			}
			did_delete = true;      //the chars are cleared now
		}

		off = mP.lineStart[row] + start_col;
		c = c1;
		for (col = start_col; col < end_col; ++col) {
			if ((mP.glif[off] != c
				|| ((int)composedP[off] != (c >= 0x80 ? c : 0))
				|| mP.deco[off].flags != deco.flags
				|| mustRedrawG == UPD_CLEAR  //screen clear pending
				|| force_next
				)
				//Skip if under a(nother) popup.
				&& !skipForPopup(row, col)
			) {
				//The bold trick may make a single row of pixels appear in the next character.  When a
				//bold character is removed, the next character should be redrawn too.  This happens for
				//our own GUI and for some xterms.
				if (term_is_xterm) {
					if (mP.glif[off] != ' ' && (mP.deco[off].flags & DECO_BOLD) != 0)
						force_next = true;
					else
						force_next = false;
				}
				mP.glif[off] = c;
				if (c >= 0x80) {
					mP.composed[off] = c;
					mP.composing[MAX_COMBINED_SYMBOLS*off] = 0;
				} else
					mP.composed[off] = 0;
				mP.deco[off].flags = deco.flags;
				if (mP.deco[off].hiId == HILITE_NULL) {
					mP.deco[off] = deco;
				}
				if (!did_delete || c != ' ') {
					charToScreen(off, row, col);
				}
			}
			mP.column[off] = -1;
			++off;
			if (col == start_col) {
				if (did_delete)
					break;
				c = c2;
			}
		}
		if (end_col == visibleColsG)
			mP.wrap[row] = false;
		if (row == visibleRowsG - 1) {    //overwritten the command line
			redrawCommlineG = true;
			if (start_col == 0 && end_col == visibleColsG
					&& c1 == ' ' && c2 == ' ' && deco.flags == 0 && !popup_overlaps_cmdline()) {
				mustClearCommlineG = false;   //command line has been cleared
			}
			if (start_col == 0)
				isModeDisplayedG = false; //mode cleared or overwritten
		}
	}
}

//Check if there should be a delay. Used before clearing or redrawing the screen or the commline
pub void
drawCheckShouldBeDelay(Boole check_msg_scroll) {
	if ((emsg_on_display || (check_msg_scroll && msg_scroll))
			&& !did_wait_return
			&& emsg_silent == 0
			&& !in_assert_fails
	) {
		uiOutFlush();
		ui_delay(1006L, true);
		emsg_on_display = false;
		if (check_msg_scroll)
			msg_scroll = false;
	}
}

//Init tabIndsG[] to zero: Clicking outside of tabs has no effect.
private void
clear_tabInds(void) {
	for (int scol = 0; scol < visibleColsG; ++scol)
		tabIndsG[scol] = 0;
}

//screen_valid -  allocate screen buffers if size changed
// If "doclear" is true: clear screen if it has been resized.
// Returns true if there is a valid screen to write to.
// Returns false when starting up and screen not initialized yet.
pub Boole
screen_valid(Boole doclear) {
	drawAllocScreen(doclear);      //allocate screen buffers if size changed
	return (mP.glif != NULL);
}

//Resize the shell to visibleRowsG and visibleColsG.
//Allocate glif[] and associated items.
//
//There may be some time between setting visibleRowsG and visibleColsG and (re)allocating
//glif[]. This happens when starting up and when (manually) changing
//the shell size. Always use screenLinesRowsG and screenLinesColsG to access items
//in glif[]. Use visibleRowsG and visibleColsG for positioning text etc. where the
//final size of the window is needed.
pub void
drawAllocScreen(Boole doclear) {
	static Boole entered = false;      //avoid recursiveness
	static Boole doneOutofmemMsg = false;   //did outofmem message

retry:
	//Allocation of the screen buffers is done only when the size changes and
	//when visibleRowsG and visibleColsG have been set and we have started doing full screen stuff.
	if ((mP.glif
				&& visibleRowsG == screenLinesRowsG
				&& visibleColsG == screenLinesColsG
				&& mP.composed
			)
			|| visibleRowsG == 0
			|| visibleColsG == 0
			|| (!fullScreenG && !mP.glif)
	) {
		return;
	}

	//It's possible that we produce an out-of-memory message below, which
	//will cause this function to be called again.  To break the loop, just return here.
	if (entered)
		return;

	int retry_count = 0;
	entered = true;

	//Note: the portal sizes are updated before reallocating the arrays, so we must not redraw here!
	++isRedrawingDisabledG;

	uiNewWindowSize();    //fit the portals in the new sized shell

	computeColumnsForRulerAndCommand();      //recompute columns for shown command and ruler

	//We're changing the size of the screen.
	//- Allocate new arrays for glif and deco.
	//- Move lines from the old arrays into the new arrays, clear extra
	//  lines (unless the screen is going to be cleared).
	//- Free the old arrays.
	//
	//If anything fails, make glif NULL, so we don't do anything!
	//Continuing with the old glif may result in a crash, because the size is wrong.
	Tab* t;
	Portal* po;
	FOR_ALL_TAB_PORTALS(t, po)
		freePortalLsizes(po);
	for (Unt i = 0; i < AUCMD_PORTAL_COUNT; ++i) {
		if (autoCommPortG[i].port)
			freePortalLsizes(autoCommPortG[i].port);
	}
	//global popup portals
	FOR_ALL_POPUPPORTS(po) {
		freePortalLsizes(po);
	}
	//tab-local popup portals
	FOR_ALL_TABS(t) {
		FOR_ALL_POPUPPORTS_IN_TAB(t, po)
			freePortalLsizes(po);
	}

	Arr(Byte) newScreenLines = LALLOC_MULT(Byte, (visibleRowsG + 1) * visibleColsG);

	//array of  blocks of MAX_COMBINED_SYMBOLS
	Arr(Unt) new_screenLinesCG =
		LALLOC_CLEAR_MULT(Unt, MAX_COMBINED_SYMBOLS * (visibleRowsG + 1) * visibleColsG);
	Arr(Unt) new_screenLinesUCG = LALLOC_MULT(Unt, (visibleRowsG + 1) * visibleColsG);
	Arr(Decoration) newScreenDecos = LALLOC_MULT(Decoration, (visibleRowsG + 1) * visibleColsG);
	//Clear columnP to avoid a warning for uninitialized memory in jump_to_mouse().
	Arr(ColNr) newScreenCols = LALLOC_CLEAR_MULT(ColNr, (visibleRowsG + 1) * visibleColsG);
	Arr(Unt) newLineStarts = LALLOC_MULT(unsigned, visibleRowsG);
	Arr(Boole) newLineWraps = LALLOC_MULT(Boole, visibleRowsG);
	Arr(Unt) new_tabInds = LALLOC_MULT(Unt, visibleColsG);
	Arr(Short) newPopupMask = LALLOC_MULT(Short, visibleRowsG * visibleColsG);
	Arr(Short) newPopupMaskNext = LALLOC_MULT(Short, visibleRowsG * visibleColsG);
	Arr(Byte) newPopupTransparency = LALLOC_MULT(Byte, visibleRowsG * visibleColsG);

	FOR_ALL_TAB_PORTALS(t, po) {
		allocLinesPortal(po);
	}
	for (Unt i = 0; i < AUCMD_PORTAL_COUNT; ++i) {
		if (autoCommPortG[i].port && autoCommPortG[i].port->lines == NULL) {
			allocLinesPortal(autoCommPortG[i].port);
		}
	}
	//global popup portals
	FOR_ALL_POPUPPORTS(po) {
		allocLinesPortal(po);
	}
	//tab-local popup portals
	FOR_ALL_TABS(t) {
		FOR_ALL_POPUPPORTS_IN_TAB(t, po) {
			allocLinesPortal(po);
		}
	}

	Boole found_null = false;
	if (!new_screenLinesCG) {
		found_null = true;
	}
	if (!newScreenLines
		|| (!new_screenLinesUCG || found_null)
		|| !newScreenDecos
		|| !newScreenCols
		|| !newLineStarts
		|| !newLineWraps
		|| !new_tabInds
		|| !newPopupMask
		|| !newPopupMaskNext
		|| !newPopupTransparency
	) {
		if (mP.glif || !doneOutofmemMsg) {
			//guess the size
			do_outofmem_msg((Ulong)((visibleRowsG + 1) * visibleColsG));
			doneOutofmemMsg = true;
		}
		EE_CLEAR(newScreenLines);
		EE_CLEAR(new_screenLinesUCG);
		EE_CLEAR(new_screenLinesCG);
		EE_CLEAR(newScreenDecos);
		EE_CLEAR(newScreenCols);
		EE_CLEAR(newLineStarts);
		EE_CLEAR(newLineWraps);
		EE_CLEAR(new_tabInds);
		EE_CLEAR(newPopupMask);
		EE_CLEAR(newPopupMaskNext);
		EE_CLEAR(newPopupTransparency);
	} else {
		doneOutofmemMsg = false;

		for (int newRow = 0; newRow < visibleRowsG; ++newRow) {
			newLineStarts[newRow] = newRow * visibleColsG;
			newLineWraps[newRow] = false;

			(void)memset(
				newScreenLines + newRow * visibleColsG, ' ', (Unt)visibleColsG * sizeof(Byte)
			);
			(void)memset(
				new_screenLinesUCG + newRow * visibleColsG, 0, (Unt)visibleColsG * sizeof(Unt)
			);
			(void)memset(
				new_screenLinesCG + MAX_COMBINED_SYMBOLS * newRow * visibleColsG,
				0,
				MAX_COMBINED_SYMBOLS * (Unt)visibleColsG * sizeof(Unt)
			);
			(void)memset(
					newScreenDecos + newRow * visibleColsG, 0, (Unt)visibleColsG * sizeof(char)
			);
			(void)memset(
					newScreenCols + newRow * visibleColsG, 0, (Unt)visibleColsG * sizeof(ColNr)
			);

			//If the screen is not going to be cleared, copy as much as possible from the old
			//screen to the new one and clear the rest (used when resizing the portal at the
			//"--more--" prompt or when executing an external command, for the GUI).
			if (!doclear) {
				int old_row = newRow + (screenLinesRowsG - visibleRowsG);
				if (old_row >= 0 && mP.glif) {
					int len = (screenLinesColsG < visibleColsG) ? screenLinesColsG : visibleColsG;

					//When switching to utf-8, don't copy characters, they may be invalid now.
					if (composedP) {
						MEMMOVE(newScreenLines + newLineStarts[newRow],
						  mP.glif + mP.lineStart[old_row], (Unt)len * sizeof(Byte)
						);
					}
					if (composedP) {
						MEMMOVE(
						  new_screenLinesUCG + newLineStarts[newRow],
						  composedP + mP.lineStart[old_row],
						  (Unt)len * sizeof(Unt)
						);
						MEMMOVE(
						  new_screenLinesCG + MAX_COMBINED_SYMBOLS * newLineStarts[newRow],
						  mP.composing + MAX_COMBINED_SYMBOLS * mP.lineStart[old_row],
						  (Unt)len * sizeof(Unt) * MAX_COMBINED_SYMBOLS
						);
					}
					MEMMOVE(
						newScreenDecos + newLineStarts[newRow],
						mP.deco + mP.lineStart[old_row], (Unt)len
					);
					MEMMOVE(
						newScreenCols + newLineStarts[newRow],
						mP.deco + mP.lineStart[old_row], (Unt)len * sizeof(ColNr)
					);
				}
			}
		}
		memset(newPopupMask, 0, visibleRowsG * visibleColsG * sizeof(short));
		memset(newPopupTransparency, 0, visibleRowsG * visibleColsG * sizeof(char));
	}

	free_screenlines();

	//NOTE: this may result in all pointers nullifying.
	mP.glif = newScreenLines;
	mP.composed = new_screenLinesUCG;
	mP.composing = new_screenLinesCG;
	mP.deco = newScreenDecos;
	mP.column = newScreenCols;
	mP.lineStart = newLineStarts;
	mP.wrap = newLineWraps;
	tabIndsG = new_tabInds;
	popupMaskG = newPopupMask;
	popupMaskNextG = newPopupMaskNext;
	popupTransparencyG = newPopupTransparency;
	needRefreshPopupMaskG = true;

	//It's important that screenLinesRowsG and screenLinesColsG reflect the actual
	//size of glif[].  Set them before calling anything.
	screenLinesRowsG = visibleRowsG;
	screenLinesColsG = visibleColsG;

	drawSetMustRedraw(UPD_CLEAR);   //need to clear the screen later
	if (doclear)
		screenclear2(true);
	clear_tabInds();


	entered = false;
	if (isRedrawingDisabledG > 0)
		--isRedrawingDisabledG;

	//Do not apply autocommands more than 3 times to avoid an endless loop
	//in case applying autocommands always changes visibleRowsG or visibleColsG.
	if (starting == 0 && ++retry_count <= 3) {
		applyAutocomms(EVENT_EEGLRESIZED, NULL, NULL, false, curBook);
		//In rare cases, autocommands may have altered visibleRowsG or visibleColsG,
		//jump back to check if we need to allocate the screen again.
		goto retry;
	}
}

private void
freeDrawObject(Draw* draw) {
	EE_CLEAR(draw->composed);
	EE_CLEAR(draw->composing);
	EE_CLEAR(draw->glif);
	EE_CLEAR(draw->deco);
	EE_CLEAR(draw->column);
	EE_CLEAR(draw->lineStart);
	EE_CLEAR(draw->wrap);
}

pub void
free_screenlines() {
   freeDrawObject(&mP);
   freeDrawObject(&stagingP);
	EE_CLEAR(tabIndsG);
	EE_CLEAR(popupMaskG);
	EE_CLEAR(popupMaskNextG);
	EE_CLEAR(popupTransparencyG);
}

//Clear the screen. May delay if there is something the user should read. Allocated the screen for
//resizing if needed. Return true when the screen was actually cleared, false if all display
//cells were marked for updating.
pub int
screenclear(void) {
	drawCheckShouldBeDelay(false);
	drawAllocScreen(false);          //allocate screen buffers if size changed
	return screenclear2(true);       //clear the screen
}

private int
screenclear2(Boole doclear) {
	if (starting == NO_SCREEN || !mP.glif)
		return false;

	int did_clear = false;

	activeDecoP = defaultDecoP;   //force setting the None colors
	drawStopHilite();   //don't want hiliting here

	//blank out glif
	for (int i = 0; i < visibleRowsG; ++i) {
		lineclear(mP.lineStart[i], (int)visibleColsG, 0);
		mP.wrap[i] = false;
	}

	if (doclear && can_clear(termCodesG[KS_CL])) {
		out_str(termCodesG[KS_CL]);      //clear the display
		did_clear = true;
		mustClearCommlineG = false;
		isModeDisplayedG = false;
	} else {
		//can't clear the screen, mark all chars with invalid decorations
		for (int i = 0; i < visibleRowsG; ++i)
			lineinvalid(mP.lineStart[i], (int)visibleColsG);
		mustClearCommlineG = true;
	}

	isScreenClearedP = true;   //can use contents of glif now

	markFollowingPortalsForRedraw(firstPor);   //redraw all regular portals
	redrawCommlineG = true;
	needRedrawTabpanelG = true;
	if (mustRedrawG == UPD_CLEAR)   //no need to clear again
		mustRedrawG = UPD_NOT_VALID;
	msg_scrolled = 0;      //compute_cmdrow() uses this
	compute_cmdrow();
	popup_redraw_all();      //redraw all popup portals
	msgRowG = commlineRowG;  //put cursor on last line for messages
	msgColG = 0;
	drawResetCursorPosition();      //don't know where cursor is now
	msg_didany = false;
	msg_didout = false;

	return did_clear;
}

//Clear one line in glif
private void
lineclear(Unt off, int width, Unt hiId) {
	(void)memset(mP.glif + off, ' ', (Unt)width * sizeof(Byte));
	(void)memset(mP.composed + off, 0, (Unt)width * sizeof(Unt));
	(void)memset(mP.deco + off, hiId, (Unt)width);
	(void)memset(mP.column + off, -1, (Unt)width * sizeof(ColNr));
}

//Mark one line in glif invalid by setting the decorations to an invalid value.
private void
lineinvalid(Unt off, int width) {
	(void)memset(mP.deco + off, -1, (Unt)width);
	(void)memset(mP.column + off, -1, (Unt)width * sizeof(ColNr));
}

//To be called when chars were sent to the terminal directly, outputting test on "screen_lnum".
private void
drawLineWasClobbered(int screen_lnum) {
	lineinvalid(mP.lineStart[screen_lnum], (int)visibleColsG);
}

//Copy part of a Screenline for vertically split portal "po".
private void
linecopy(int to, int from, Portal* po) {
	Unt offTo = mP.lineStart[to] + po->windowCol;
	Unt offFrom = mP.lineStart[from] + po->windowCol;

	MEMMOVE(mP.glif + offTo, mP.glif + offFrom, po->width * sizeof(Byte));

	MEMMOVE(composedP + offTo, composedP + offFrom, po->width * sizeof(Unt));
	MEMMOVE(
		mP.composing + MAX_COMBINED_SYMBOLS*offTo,
		mP.composing + MAX_COMBINED_SYMBOLS*offFrom,
		MAX_COMBINED_SYMBOLS * po->width * sizeof(Unt)
	);
	MEMMOVE( mP.deco + offTo, mP.deco + offFrom, po->width);
	MEMMOVE(mP.column + offTo, mP.column + offFrom, po->width * sizeof(ColNr));
}

//Return true if clearing with term string "p" would work.
//It can't work when the string is empty or it won't set the right background.
//Don't clear to end-of-line when there are popups, it may cause flicker.
private int
can_clear(S p) {
	return (p[0] != ZERO
				&& (*termCodesG[KS_UT] != ZERO)
				&& !(p == termCodesG[KS_CE] && popup_visible)
	);
}

//Use whenever cursor was moved because of outputting
//something directly to the screen (shell commands) or a terminal control code.
pub void
drawResetCursorPosition(void) {
	screenCursRowG = 9999;
	screenCursColG = 9999;
}

//Move the cursor to position "row","col" in the screen.
//This tries to find the most efficient way to move, minimizing the number of
//characters sent to the terminal.
pub void
drawMoveCursor(int row, int col) {
#define GOTO_COST   7   //assume a termMoveCursor() takes about 7 chars
#define HIGHL_COST  5   //assume unhilite takes 5 chars

#define PLAN_LE    1
#define PLAN_CR    2
#define PLAN_NL    3
#define PLAN_WRITE 4
	//Can't use glif unless initialized
	if (!mP.glif)
		return;
	if (col == screenCursColG && row == screenCursRowG)
		return;

	int i;
	int plan;
	int cost;
	int wouldbe_col;
	int noinvcurs;
	S bs;
	int goto_cost;

	//Check for valid position.
	if (row < 0)   //portal without text lines?
		row = 0;
	if (row >= screenLinesRowsG)
		row = screenLinesRowsG - 1;
	if (col >= screenLinesColsG)
		col = screenLinesColsG - 1;

	//check if no cursor movement is allowed in hilite mode
	if (activeDecoP.flags != 0 && *termCodesG[KS_MS] == ZERO)
		noinvcurs = HIGHL_COST;
	else
		noinvcurs = 0;
	goto_cost = GOTO_COST + noinvcurs;

	//Plan how to do the positioning:
	//1. Use CR to move it to column 0, same row.
	//2. Use termCodesG[KS_LE] to move it a few columns to the left.
	//3. Use NL to move a few lines down, column 0.
	//4. Move a few columns to the right with termCodesG[KS_ND] or by writing chars.
	//
	//Don't do this if the cursor went beyond the last column, the cursor
	//position is unknown then (some terminals wrap, some don't )
	//
	//First check if the hiliting decorations allow us to write
	//characters to move the cursor to the right.
	if (row >= screenCursRowG && screenCursColG < visibleColsG) {
		//If the cursor is in the same row, bigger col, we can use CR or termCodesG[KS_LE].
		bs = NULL;
		char activeDeco = activeDecoP.flags;
		if (row == screenCursRowG && col < screenCursColG) {
			bs = termCodesG[KS_LE];          //"cursor left"
			if (*bs)
				cost = (screenCursColG - col) * (int)STRLEN(bs);
			else
				cost = 999;
			if (col + 1 < cost) {     //using CR is less characters
				plan = PLAN_CR;
				wouldbe_col = 0;
				cost = 1;          //CR is just one character
			} else {
				plan = PLAN_LE;
				wouldbe_col = col;
			}
			if (noinvcurs) {         //will stop hiliting
				cost += noinvcurs;
				activeDeco = 0;
			}
		}
		//If the cursor is above where we want to be, we can use CR LF.
		ei (row > screenCursRowG) {
			plan = PLAN_NL;
			wouldbe_col = 0;
			cost = (row - screenCursRowG) * 2;  //CR LF
			if (noinvcurs) {         //will stop hiliting
				cost += noinvcurs;
				activeDeco = 0;
			}
		}

		//If the cursor is in the same row, smaller col, just use write.
		else {
			plan = PLAN_WRITE;
			wouldbe_col = screenCursColG;
			cost = 0;
		}

		//Check if any characters that need to be written have the correct decorations. Also avoid
		//UTF-8 characters.
		i = col - wouldbe_col;
		Decoration* dec;
		if (i > 0)
			cost += i;
		if (cost < goto_cost && i > 0) {
			//Check if the decorations are correct without additionally stopping hiliting
			dec = mP.deco + mP.lineStart[row] + wouldbe_col;
			for (; i != 0 && dec->flags == activeDeco; dec++)
				--i;
			if (i != 0) {
				//Try if it works when hiliting is stopped here.
				if ((--dec)->flags == 0) {
					cost += noinvcurs;
					while (i && (dec++)->flags == 0)
						--i;
				}
				if (i != 0)
					cost = 999;   //different decorations, don't do it
			}
			//Don't use an UTF-8 char for positioning, it's slow.
			for (i = wouldbe_col; i < col; ++i) {
				if (composedP[mP.lineStart[row] + i] != 0) {
					cost = 999;
					break;
				}
			}
		}

		//We can do it without termMoveCursor()!
		if (cost < goto_cost) {
			if (plan == PLAN_LE) {
				if (noinvcurs)
					drawStopHilite();
				while (screenCursColG > col) {
					out_str(bs);
					--screenCursColG;
				}
			} ei (plan == PLAN_CR) {
				if (noinvcurs)
					drawStopHilite();
				out_char('\r');
				screenCursColG = 0;
			} ei (plan == PLAN_NL) {
				if (noinvcurs)
					drawStopHilite();
				while (screenCursRowG < row) {
					out_char('\n');
					++screenCursRowG;
				}
				screenCursColG = 0;
			}

			i = col - screenCursColG;
			if (i > 0) {
				//Use cursor-right if it's one character only.  Avoids removing a line of pixels from
				//the last bold char, when using the bold trick in the GUI.
				if (termCodesG[KS_ND][0] != ZERO && termCodesG[KS_ND][1] == ZERO) {
					while (i-- > 0)
					out_char(*termCodesG[KS_ND]);
				} else {
					int off = mP.lineStart[row] + screenCursColG;
					while (i-- > 0) {
						if (getDecoFlags(mP.deco[off].hiId) != activeDecoP.flags)
						  drawStopHilite();
						out_char(mP.glif[off]);
						++off;
					}
				}
			}
		}
	} else
		cost = 999;

	if (cost >= goto_cost) {
		if (noinvcurs)
			drawStopHilite();
		if (row == screenCursRowG && (col > screenCursColG) && *termCodesG[KS_CRI] != ZERO)
			term_cursor_right(col - screenCursColG);
		else
			termMoveCursor(row, col);
	}
	screenCursRowG = row;
	screenCursColG = col;
}

//Set cursor to its position in the current portal.
pub void
setcursor(void) {
	setcursor_mayforce(false);
}

//Set cursor to its position in the current portal. When "force" is true also when not redrawing
pub void
setcursor_mayforce(int force) {
	if (force || redrawing()) {
		whValidateCursor();
		drawMoveCursor(curPor->windowRow + curPor->cursorRow, curPor->windowCol + (curPor->cursorCol));
	}
}

//Insert 'line_count' lines at 'row' in portal 'po'.
//If 'invalid' is true the po->lines[].bookLnum is invalidated.
//If 'mayclear' is true the screen will be cleared if it is faster than scrolling.
//Return FAIL if the lines are not inserted, OK for success.
pub int
insertLinesIntoPortal(
	Portal* po,
	int row,
	int line_count,
	int invalid,
	int mayclear
) {
	if (invalid)
		po->validLines = 0;

	//with only a few lines it's not worth the effort
	if (po->height < 5)
		return FAIL;

	//with the popup menu visible this might not work correctly
	if (pum_visible())
		return FAIL;

	if (line_count > (int)po->height - row)
		line_count = (int)po->height - row;

	int retval = doPortalLines(po, row, line_count, mayclear, false, 0);
	if (retval != MAYBE)
		return retval;

	//If there is a next portal or a status line, we first try to delete the lines at the bottom
	//to avoid messing what is after the portal. If this fails and there are following portals,
	//don't do anything to avoid messing up those portals, better just redraw.
	Boole did_delete = false;
	if (drawDeleteLinesFromScreen(0, po->windowRow + po->height - line_count,
				 line_count, (int)visibleRowsG, 0, NULL) == OK
	) {
		did_delete = true;
	} ei (po->next) {
		return FAIL;
	}
	//if no lines deleted, blank the lines that will end up below the portal
	if (!did_delete) {
		po->statusLineNeedsRedraw = true;
		redrawCommlineG = true;
		int nextrow = po->windowRow + po->height + STATUS_HEIGHT;
		int lastrow = nextrow + line_count;
		if (lastrow > visibleRowsG)
			lastrow = visibleRowsG;
		fillRowsWithTwoChars(
			nextrow - line_count, lastrow - line_count, po->windowCol, (int)P_ENDCOL(po), ' ', ' ',
			defaultDecoP
		);
	}

	if (drawInsertLines(0, po->windowRow + row, line_count, (int)visibleRowsG, 0, NULL) == FAIL) {
		//deletion will have messed up other portals
		if (did_delete) {
			po->statusLineNeedsRedraw = true;
			markFollowingPortalsForRedraw(po->next);
		}
		return FAIL;
	}

	return OK;
}

//Delete "line_count" portal lines at "row" in portal "po".
//If "invalid" is true curPor->lines[] is invalidated.
//If "mayclear" is true the screen will be cleared if it is faster than scrolling
//Return OK for success, FAIL if the lines are not deleted.
pub int
deleteLinesFromPortal(
	Portal   *po,
	int      row,
	int      line_count,
	int      invalid,
	int      mayclear,
	Unt      clearHiId       //for clearing lines
){
	if (invalid)
		po->validLines = 0;

	if (line_count > (int)po->height - row)
		line_count = (int)po->height - row;

	int retval = doPortalLines(po, row, line_count, mayclear, true, clearHiId);
	if (retval != MAYBE)
		return retval;

	if (drawDeleteLinesFromScreen(0, po->windowRow + row, line_count,
					(int)visibleRowsG, clearHiId, NULL) == FAIL)
		return FAIL;

	//Try to put the status lines at the correct place. If we can't do that, they have to be redrawn.
	if (drawInsertLines(0, po->windowRow + po->height - line_count,
					line_count, (int)visibleRowsG, clearHiId, NULL) == FAIL
	){
		po->statusLineNeedsRedraw = true;
		markFollowingPortalsForRedraw(po->next);
	}
	//If this is the last portal and there is no status line, redraw the command line later
	else
		redrawCommlineG = true;
	return OK;
}

//Common code for insertLinesIntoPortal() and deleteLinesFromPortal().
//Return OK or FAIL when the work has been done. Return MAYBE when not finished yet.
private int
doPortalLines(
	Portal   *po,
	int row,
	int line_count,
	int mayclear,
	int del,
	Unt clearHiId
) {
	if (!redrawing() || line_count <= 0)
		return FAIL;

	//When inserting lines would result in loss of command output, just redraw the lines.
	if (avoidLineInsertionS && !del)
		return FAIL;

	//only a few lines left: redraw is faster
	if (mayclear && visibleRowsG - line_count < 5 && po->width == topframeG->width) {
		if (!avoidLineInsertionS)
			screenclear();       //will set po->validLines to 0
		return FAIL;
	}

	//this doesn't work when there are popups visible
	if (popup_visible)
		return FAIL;

	//Delete all remaining lines
	if (row + line_count >= (int)po->height) {
		fillRowsWithTwoChars(po->windowRow + row, po->windowRow + po->height,
			po->windowCol, (int)P_ENDCOL(po), ' ', ' ', defaultDecoP);
		return OK;
	}

	//When scrolling, the message on the command line should be cleared, otherwise it will stay
	//there forever. Don't do this when avoiding to insert lines.
	if (!avoidLineInsertionS)
		mustClearCommlineG = true;

	//If the terminal can set a scroll region, use that.
	//Always do this in a vertically split portal. This will redraw from glif[] when
	//t_CV isn't defined. That's faster than using drawLineOnScreen().
	//Don't use a scroll region when we are going to redraw the text, writing a character in the
	//lower right corner of the scroll region may cause a scroll-up .
	if (scroll_region || po->width != topframeG->width) {
		if (scroll_region && (po->width == topframeG->width || *termCodesG[KS_CSV] != ZERO))
			scroll_region_set(po, row);
		int retval;
		if (del)
			retval = drawDeleteLinesFromScreen(
				po->windowRow + row, 0, line_count, po->height - row, clearHiId, po
			);
		else
			retval =
				drawInsertLines(po->windowRow + row, 0, line_count, po->height - row, clearHiId, po);
		if (scroll_region && (po->width == topframeG->width || *termCodesG[KS_CSV] != ZERO))
			scroll_region_reset();
		return retval;
	}

	if (po->next) //don't delete/insert on fast terminal
		return FAIL;

	return MAYBE;
}

//portal 'po' and everything after it is messed up, mark it for redraw
private void
markFollowingPortalsForRedraw(Portal* po) {
	while (po) {
		redrawPortLater(po, UPD_NOT_VALID);
		po->statusLineNeedsRedraw = true;
		po = po->next;
	}
	redrawCommlineG = true;
}

//The rest of the routines in this section perform screen manipulations. The given operation is
//performed physically on the screen. The corresponding change is also made to the internal screen
//image. In this way, the editor anticipates the effect of editing changes on the appearance of
//the screen. That way, when we call screenupdate a complete redraw isn't usually
//necessary. Another advantage is that we can keep adding code to anticipate
//screen changes, and in the meantime, everything still works.

//types for inserting or deleting lines
#define USE_T_CAL   1
#define USE_T_CDL   2
#define USE_T_AL    3
#define USE_T_CE    4
#define USE_T_DL    5
#define USE_T_SR    6
#define USE_NL      7
#define USE_T_CD    8
#define USE_REDRAW  9

//insert lines on the screen and update glif[]
//"end" is the line after the scrolled part. Normally it is visibleRowsG.
//When scrolling region used "off" is the offset from the top for the region.
//"row" and "end" are relative to the start of the region.
//
//return FAIL for failure, OK for success.
pub int
drawInsertLines(
	int off,
	int row,
	int line_count,
	int end,
	int clearHiId,
	Portal* po       //NULL or portal to use width from
){
	int i;
	int j;
	int cursor_row;
	int cursor_col = 0;
	int type;
	int can_ce = can_clear(termCodesG[KS_CE]);
	//FAIL if
	//- there is no valid screen
	//- the line count is less than one
	//- the line count is more than 'ttyscroll'
	//- "end" is more than "visibleRowsG" (safety check, should not happen)
	//- redrawing for a callback and there is a modeless selection
	//- there is a popup portal
	if (!screen_valid(true)
		 || line_count <= 0
		 || end > visibleRowsG
		 || redrawingForCallbackP > 0
		 || popup_visible
	)
		return FAIL;

	//There are seven ways to insert lines:
	//0. When in a vertically split portal and t_CV isn't set, redraw the
	//  characters from glif[].
	//1. Use termCodesG[KS_CD] (clear to end of display) if it exists and the result of
	//   the insert is just empty lines
	//2. Use termCodesG[KS_CAL] (insert multiple lines) if it exists and termCodesG[KS_AL] is not
	//   present or line_count > 1. It looks better if we do all the inserts at once.
	//3. Use termCodesG[KS_CDL] (delete multiple lines) if it exists and the result of the
	//   insert is just empty lines and termCodesG[KS_CE] is not present or line_count > 1.
	//4. Use termCodesG[KS_AL] (insert line) if it exists.
	//5. Use termCodesG[KS_CE] (erase line) if it exists and the result of the insert is
	//   just empty lines.
	//6. Use termCodesG[KS_DL] (delete line) if it exists and the result of the insert is
	//   just empty lines.
	//7. Use termCodesG[KS_SR] (scroll reverse) if it exists and inserting at row 0 and
	//   the 'da' flag is not set or we have clear line capability.
	//8. redraw the characters from glif[].
	//
	//Careful: In a hpterm scroll reverse doesn't work as expected, it moves
	//the scrollbar for the portal. It does have insert line, use that if it exists.
	int result_empty = (row + line_count >= end);
	if (po && po->width != topframeG->width && *termCodesG[KS_CSV] == ZERO) {
		//Avoid that lines are first cleared here and then redrawn, which
		//results in many characters updated twice. This happens with CTRL-F
		//in a vertically split portal. With line-by-line scrolling USE_REDRAW should be faster.
		if (line_count > 3)
			return FAIL;
		type = USE_REDRAW;
	} ei (can_clear(termCodesG[KS_CD]) && result_empty)
		type = USE_T_CD;
	ei (*termCodesG[KS_CAL] != ZERO
			&& (line_count > 1 || *termCodesG[KS_AL] == ZERO)
	)
		type = USE_T_CAL;
	ei (*termCodesG[KS_CDL] != ZERO && result_empty && (line_count > 1 || !can_ce))
		type = USE_T_CDL;
	ei (*termCodesG[KS_AL] != ZERO)
		type = USE_T_AL;
	ei (can_ce && result_empty)
		type = USE_T_CE;
	ei (*termCodesG[KS_DL] != ZERO && result_empty)
		type = USE_T_DL;
	ei (*termCodesG[KS_SR] != ZERO && row == 0 && (*termCodesG[KS_DA] == ZERO || can_ce))
		type = USE_T_SR;
	else
		return FAIL;

	//For clearing lines, drawDeleteLinesFromScreen() is used. This will also take care of t_db
	//if necessary
	if (type == USE_T_CD || type == USE_T_CDL || type == USE_T_CE || type == USE_T_DL)
		return drawDeleteLinesFromScreen(off, row, line_count, end, 0, po);

	//If text is retained below the screen, first clear or delete as many
	//lines at the bottom of the portal as are about to be inserted so that
	//the deleted lines won't later surface during a drawDeleteLinesFromScreen.
	if (*termCodesG[KS_DB])
		drawDeleteLinesFromScreen(off, end - line_count, line_count, end, 0, po);

	if (po && po->windowCol != 0 && *termCodesG[KS_CSV] != ZERO && *termCodesG[KS_CCS] == ZERO)
		cursor_col = po->windowCol;

	if (*termCodesG[KS_CCS] != ZERO)      //cursor relative to region
		cursor_row = row;
	else
		cursor_row = row + off;

	//Shift lineStart[] line_count down to reflect the inserted lines.
	//Clear the inserted lines in glif[].
	row += off;
	end += off;
	for (i = 0; i < line_count; ++i) {
		if (po && po->width != topframeG->width) {
			//need to copy part of a line
			j = end - 1 - i;
			while ((j -= line_count) >= row)
				linecopy(j + line_count, j, po);
			j += line_count;
			if (can_clear(u8" "))
				lineclear(mP.lineStart[j] + po->windowCol, po->width, clearHiId);
			else
				lineinvalid(mP.lineStart[j] + po->windowCol, po->width);
			mP.wrap[j] = false;
		} else {
			j = end - 1 - i;
			Unt temp = mP.lineStart[j];
			while ((j -= line_count) >= row) {
				mP.lineStart[j + line_count] = mP.lineStart[j];
				mP.wrap[j + line_count] = mP.wrap[j];
			}
			mP.lineStart[j + line_count] = temp;
			mP.wrap[j + line_count] = false;
			if (can_clear(u8" "))
				lineclear(temp, (int)visibleColsG, clearHiId);
			else
				lineinvalid(temp, (int)visibleColsG);
		}
	}

	drawStopHilite();
	drawMoveCursor(cursor_row, cursor_col);
	if (clearHiId != 0)
		startDrawingHilite(clearHiId);

	//redraw the characters
	if (type == USE_REDRAW)
		redraw_block(row, end, po);
	ei (type == USE_T_CAL) {
		term_append_lines(line_count);
		drawResetCursorPosition();      //don't know where cursor is now
	} else {
		for (i = 0; i < line_count; i++) {
			if (type == USE_T_AL) {
				if (i && cursor_row != 0)
					drawMoveCursor(cursor_row, cursor_col);
				out_str(termCodesG[KS_AL]);
			} else  //type == USE_T_SR
				out_str(termCodesG[KS_SR]);
			drawResetCursorPosition();       //don't know where cursor is now
		}
	}

	//With scroll-reverse and 'da' flag set we need to clear the lines that
	//have been scrolled down into the region.
	if (type == USE_T_SR && *termCodesG[KS_DA]) {
		for (i = 0; i < line_count; ++i) {
			drawMoveCursor(off + i, cursor_col);
			out_str(termCodesG[KS_CE]);
			drawResetCursorPosition();       //don't know where cursor is now
		}
	}

	needRedrawTabpanelG = true;

	return OK;
}

//Delete lines on the screen and update glif[].
//"end" is the line after the scrolled part. Normally it is visibleRowsG.
//When scrolling region used "off" is the offset from the top for the region.
//"row" and "end" are relative to the start of the region.
//
//Return OK for success, FAIL if the lines are not deleted.
pub int
drawDeleteLinesFromScreen(
	int off,
	int row,
	int line_count,
	int end,
	Int clearHiId,   //used for clearing lines
	Portal* po      //NULL or portal to use width from
){
	int j;
	int i;
	int cursor_row;
	int cursor_col = 0;
	int cursor_end;
	int result_empty;   //result is empty until end of region
	int can_delete;   //deleting line codes can be used
	int type;

	//FAIL if
	//- there is no valid screen
	//- the screen has to be redrawn completely
	//- the line count is less than one
	//- the line count is more than 'ttyscroll'
	//- "end" is more than "visibleRowsG" (safety check, should not happen)
	//- redrawing for a callback and there is a modeless selection
	if (!screen_valid(true)
			|| line_count <= 0
			|| end > visibleRowsG
			|| redrawingForCallbackP > 0
	)
		return FAIL;

	//Check if the rest of the current region will become empty.
	result_empty = row + line_count >= end;

	//We can delete lines only when 'db' flag not set or when 'ce' option available.
	can_delete = (*termCodesG[KS_DB] == ZERO || can_clear(termCodesG[KS_CE]));

	//There are six ways to delete lines:
	//0. When in a vertically split portal and t_CV isn't set, redraw the
	//  characters from glif[].
	//1. Use termCodesG[KS_CD] if it exists and the result is empty.
	//2. Use newlines if row == 0 and count == 1 or termCodesG[KS_CDL] does not exist.
	//3. Use termCodesG[KS_CDL] (delete multiple lines) if it exists and line_count > 1 or
	//   none of the other ways work.
	//4. Use termCodesG[KS_CE] (erase line) if the result is empty.
	//5. Use termCodesG[KS_DL] (delete line) if it exists.
	//6. redraw the characters from glif[].
	if (po && po->width != topframeG->width && *termCodesG[KS_CSV] == ZERO) {
		//Avoid that lines are first cleared here and then redrawn, which results in many
		//characters updated twice.  This happens with CTRL-F in a vertically split portal.
		//With line-by-line scrolling USE_REDRAW should be faster.
		if (line_count > 3)
			return FAIL;
		type = USE_REDRAW;
	} ei (can_clear(termCodesG[KS_CD]) && result_empty)
		type = USE_T_CD;
	ei (row == 0 && (line_count == 1 || *termCodesG[KS_CDL] == ZERO))
		type = USE_NL;
	ei (*termCodesG[KS_CDL] != ZERO && line_count > 1 && can_delete)
		type = USE_T_CDL;
	ei (can_clear(termCodesG[KS_CE]) && result_empty && (po == NULL || po->width == topframeG->width))
		type = USE_T_CE;
	ei (*termCodesG[KS_DL] != ZERO && can_delete)
		type = USE_T_DL;
	ei (*termCodesG[KS_CDL] != ZERO && can_delete)
		type = USE_T_CDL;
	else
		return FAIL;

	if (po && po->windowCol != 0 && *termCodesG[KS_CSV] != ZERO && *termCodesG[KS_CCS] == ZERO)
		cursor_col = po->windowCol;

	if (*termCodesG[KS_CCS] != ZERO) {       //cursor relative to region
		cursor_row = row;
		cursor_end = end;
	} else {
		cursor_row = row + off;
		cursor_end = end + off;
	}

	//Now shift lineStart[] line_count up to reflect the deleted lines.
	//Clear the inserted lines in glif[].
	row += off;
	end += off;
	for (i = 0; i < line_count; ++i) {
		if (po && po->width != topframeG->width) {
			//need to copy part of a line
			j = row + i;
			while ((j += line_count) <= end - 1)
				linecopy(j - line_count, j, po);
			j -= line_count;
			if (can_clear(u8" "))
				lineclear(mP.lineStart[j] + po->windowCol, po->width, clearHiId);
			else
				lineinvalid(mP.lineStart[j] + po->windowCol, po->width);
			mP.wrap[j] = false;
		} else {
			//whole width, moving the line pointers is faster
			j = row + i;
			Unt temp = mP.lineStart[j];
			while ((j += line_count) <= end - 1) {
				mP.lineStart[j - line_count] = mP.lineStart[j];
				mP.wrap[j - line_count] = mP.wrap[j];
			}
			mP.lineStart[j - line_count] = temp;
			mP.wrap[j - line_count] = false;
			if (can_clear(u8" "))
				lineclear(temp, (int)visibleColsG, clearHiId);
			else
				lineinvalid(temp, (int)visibleColsG);
		}
	}

	if (activeDecoP.hiId != clearHiId)
		drawStopHilite();
	if (clearHiId != 0)
		startDrawingHilite(clearHiId);

	//redraw the characters
	if (type == USE_REDRAW)
		redraw_block(row, end, po);
	ei (type == USE_T_CD) {    //delete the lines
		drawMoveCursor(cursor_row, cursor_col);
		out_str(termCodesG[KS_CD]);
		drawResetCursorPosition();         //don't know where cursor is now
	} ei (type == USE_T_CDL) {
		drawMoveCursor(cursor_row, cursor_col);
		term_delete_lines(line_count);
		drawResetCursorPosition();         //don't know where cursor is now
	}
	//Deleting lines at top of the screen or scroll region: Just scroll
	//the whole screen (scroll region) up by outputting newlines on the last line.
	ei (type == USE_NL) {
		drawMoveCursor(cursor_end - 1, cursor_col);
		for (i = line_count; --i >= 0; )
			out_char('\n');      //cursor will remain on same line
	} else {
		for (i = line_count; --i >= 0; ) {
			if (type == USE_T_DL) {
				drawMoveCursor(cursor_row, cursor_col);
				out_str(termCodesG[KS_DL]);      //delete a line
			} else { //type == USE_T_CE
				drawMoveCursor(cursor_row + i, cursor_col);
				out_str(termCodesG[KS_CE]);      //erase a line
			}
			drawResetCursorPosition();      //don't know where cursor is now
		}
	}

	//If the 'db' flag is set, we need to clear the lines that have been
	//scrolled up at the bottom of the region.
	if (*termCodesG[KS_DB] && (type == USE_T_DL || type == USE_T_CDL)) {
		for (i = line_count; i > 0; --i) {
			drawMoveCursor(cursor_end - i, cursor_col);
			out_str(termCodesG[KS_CE]);      //erase a line
			drawResetCursorPosition();      //don't know where cursor is now
		}
	}

	needRedrawTabpanelG = true;

	return OK;
}

//Return true when postponing displaying the mode message: when not redrawing or inside a mapping
pub int
skip_showmode(void) {
	//Call char_avail() only when we are going to show something, because it
	//takes a bit of time. redrawing() may also call char_avail().
	if (global_busy
		|| msg_silent != 0
		|| !redrawing()
		|| (char_avail() && !keyWasTypedG)
	) {
		redrawModeG = true;      //show mode later
		return true;
	}
	return false;
}

private void
ruler(Portal* po, int always) {
	int empty_line = false;

	//Check if cursor.lnum is valid, since ruler() may be called
	//after deleting lines, before cursor.lnum is corrected.
	if (po->cursor.lnum > po->book->mem.lineCount)
		return;

	if (p_ruf) {
		statusLineOrRuler(po, true);
		return;
	}

	//Check if not in Insert mode and the line is empty (will show "0-1").
	if ((stateG & MODE_INSERT) == 0 && *memGetLine(po->book, po->cursor.lnum, false) == ZERO)
		empty_line = true;

	//Only draw the ruler when something changed.
	validate_virtcol_win(po);
	if (redrawCommlineG
		|| always
		|| po->cursor.lnum != po->ruler.pos.lnum
		|| po->cursor.col != po->ruler.pos.col
		|| po->virtCol != po->ruler.virtCol
		|| po->cursor.coladd != po->ruler.pos.coladd
		|| po->topLine != po->ruler.topLine
		|| po->book->mem.lineCount != po->ruler.lineCount
		|| po->topFill != po->ruler.topFill
		|| empty_line != po->ruler.isLineEmpty
	){
		int row;
		int fillchar;
		int off;
		int width;
		ColNr   virtcol;
#define RULER_BUF_LEN 70
		Byte buffer[RULER_BUF_LEN];
		int bufferlen;
		Byte rel_pos[RULER_BUF_LEN];
		int rel_poslen;
		int this_ru_col;

		cursor_off();
		Decoration deco;
		row = statusline_row(po);
		fillchar = statusLineNextChar(OUT &deco, po);
		off = po->windowCol;
		width = po->width;

		//In list mode virtcol needs to be recomputed
		virtcol = po->virtCol;
		if (po->o.list && listCharsG.tab1 == ZERO) {
			po->o.list = false;
			bookGetVirtualColInVirtualMode(po, &po->cursor, NULL, &virtcol, NULL);
			po->o.list = true;
		}

		//row number, column number is appended
		//l10n: leave as-is unless a space after the comma is preferred
		//l10n: do not add any row/column label, due to the limited space
		bufferlen = eeSnprintf(buffer, RULER_BUF_LEN, _("%ld,"),
			(po->book->mem.flags & ML_EMPTY)
				? 0L
				: (Long)(po->cursor.lnum));
		bufferlen += col_print(buffer + bufferlen, RULER_BUF_LEN - bufferlen,
				empty_line ? 0 : (int)po->cursor.col + 1,
				(int)virtcol + 1);

		//Add a "50%" if there is room for it.
		//On the last line, don't print in the last column (scrolls the screen up on some terminals).
		rel_poslen = get_rel_pos(po, rel_pos, RULER_BUF_LEN);
		int n1 = bufferlen + eeglStrSize(rel_pos); //scratch value

		this_ru_col = rulerColP - (visibleColsG - width);
		//Never use more than half the portal/screen width, leave the other half for the filename.
		int n2 = (width + 1) / 2; //scratch value
		if (this_ru_col < n2)
			this_ru_col = n2;
		if (this_ru_col + n1 < width) {
			//need at least space for rel_pos + ZERO
			while (this_ru_col + n1 < width
					&& RULER_BUF_LEN > bufferlen + rel_poslen + 1) {  //+1 for ZERO
				bufferlen += mb_char2bytes(fillchar, buffer + bufferlen);
				++n1;
			}
			bufferlen += eeSnprintf(buffer + bufferlen, RULER_BUF_LEN - bufferlen,
					"%s", rel_pos);
		}
		//Truncate at portal boundary.
		for (n1 = 0, n2 = 0; buffer[n1] != ZERO; n1 += utfCharLen(buffer + n1)) {
			n2 += mb_ptr2cells(buffer + n1);
			if (this_ru_col + n2 > width) {
				bufferlen = n1;
				buffer[bufferlen] = ZERO;
				break;
			}
		}

		drawText(buffer, row, this_ru_col + off, deco.flags);
		n1 = redrawCommlineG;
		fillRowsWithTwoChars(
			row, row + 1, this_ru_col + off + bufferlen, (off + width), fillchar, fillchar, deco
		);
		//don't redraw the command line because of showing the ruler
		redrawCommlineG = n1;
		po->cursor = po->cursor;
		po->virtCol = po->virtCol;
		po->ruler.isLineEmpty = empty_line;
		po->topLine = po->topLine;
		po->ruler.lineCount = po->book->mem.lineCount;
		po->topFill = po->topFill;
	}
}

//Show the current mode and ruler.
//If mustClearCommlineG, clear the rest of the cmdline. If not mustClearCommlineG, there may be a
//message there that needs to be cleared only if a mode is shown. If redrawModeG is true show or
//clear the mode. Return the length of the message (0 if no message).
pub int
showmode(void) {
	int      length = 0;
	int      do_mode;
	char     flags;
	int      nwr_save;

	do_mode = p_smd && msg_silent == 0
		&& ((stateG & MODE_INSERT)
				|| restart_edit != ZERO
				|| visIsActiveG);
	if (do_mode || reg_recording != 0) {
		if (skip_showmode())
			return 0;      //show mode later

		nwr_save = need_wait_return;

		//wait a bit before overwriting an important message
		drawCheckShouldBeDelay(false);

		//if the cmdline is more than one line high, erase top lines
		int need_clear = mustClearCommlineG;
		if (mustClearCommlineG && commlineRowG < visibleRowsG - 1)
			msgClearCommline();         //will reset mustClearCommlineG

		//Position on the last line in the portal, column 0
		msg_pos_mode();
		cursor_off();
		flags = getDecoFlags(HILITE_ModeName);         //hilite mode
		if (do_mode) {
			msgPutsDeco(u8"--", flags);
			//CTRL-X in Insert mode
			if (editSubmodeMsgG) {
				//These messages can get Long, avoid a wrap in a narrow
				//portal. Prefer showing editSubmodeExtraMsgG.
				length = (visibleRowsG - msgRowG) * visibleColsG - 3;
				if (editSubmodeExtraMsgG)
					length -= eeglStrSize(editSubmodeExtraMsgG);
				if (length > 0) {
					if (editSubmodePreMsgG)
						length -= eeglStrSize(editSubmodePreMsgG);
					if (length - eeglStrSize(editSubmodeMsgG) > 0) {
						if (editSubmodePreMsgG)
						  msgPutsDeco(editSubmodePreMsgG, flags);
						msgPutsDeco(editSubmodeMsgG, flags);
					}
					if (editSubmodeExtraMsgG) {
						msgPutsDeco(u8" ", flags);  //add a space in between
						char subDeco = getDecoFlags(editSubmodeHiG);
						msgPutsDeco(editSubmodeExtraMsgG, subDeco);
					}
				}
			} else {
				if (stateG & MODE_INSERT) {
					msgPutsDeco(_(" INSERT"), flags);
				} ei (restart_edit == 'I' || restart_edit == 'i'
						|| restart_edit == 'a' || restart_edit == 'A'
				)
					msgPutsDeco(_(" (insert)"), flags);
				ei (restart_edit == 'R')
					msgPutsDeco(_(" (replace)"), flags);

				if (visIsActiveG) {
					S p;
					//Don't concatenate separate words to avoid translation problems.
					switch ((visModeG == Ctrl_V) * 2 + (visModeG == 'V')) {
					case 0:   p = N_(" VISUAL"); break;
					case 1:   p = N_(" VISUAL LINE"); break;
					case 2:   p = N_(" VISUAL BLOCK"); break;
					case 4:   p = N_(" SELECT"); break;
					case 5:   p = N_(" SELECT LINE"); break;
					default:  p = N_(" SELECT BLOCK"); break;
					}
					msgPutsDeco(_(p), flags);
				}
				msgPutsDeco(u8" --", flags);
			}

			need_clear = true;
		}
		if (reg_recording != 0 && editSubmodeMsgG == NULL) {  //otherwise it gets too Long
			recording_mode(flags);
			need_clear = true;
		}

		isModeDisplayedG = true;
		if (need_clear || mustClearCommlineG || redrawModeG)
			msg_clr_eos();
		msg_didout = false;      //overwrite this message
		length = msgColG;
		msgColG = 0;
		need_wait_return = nwr_save;   //never ask for hit-return for this
	} ei (mustClearCommlineG && msg_silent == 0)
		//Clear the whole command line.  Will reset "mustClearCommlineG".
		msgClearCommline();
	ei (redrawModeG) {
		msg_pos_mode();
		msg_clr_eos();
	}

	//In Visual mode the size of the selected area must be redrawn.
	if (visIsActiveG)
	clear_showcmd();

	redrawCommlineG = false;
	redrawModeG = false;
	mustClearCommlineG = false;

	return length;
}

//Position for a mode message.
private void
msg_pos_mode(void) {
	msgColG = 0;
	msgRowG = visibleRowsG - 1;
}

//Delete mode message.  Used when ESC is typed which is expected to end
//Insert mode (but Insert mode didn't end yet!). Caller should check "isModeDisplayedG".
pub void
unshowmode(int force) {
	//Don't delete it right now, when not redrawing or inside a mapping.
	if (!redrawing() || (!force && char_avail() && !keyWasTypedG))
		redrawCommlineG = true;      //delete mode later
	else
		clearmode();
}

//Clear the mode message.
pub void
clearmode(void) {
	int msgRowSaved = msgRowG;
	int saveMsgCol = msgColG;

	msg_pos_mode();
	if (reg_recording != 0)
		recording_mode(getDecoFlags(HILITE_ModeName));
	msg_clr_eos();

	msgColG = saveMsgCol;
	msgRowG = msgRowSaved;
}

private void
recording_mode(char flags) {
	msgPutsDeco(_("recording"), flags);
	Byte s[4];

	SPRINTF(s, " @%c", reg_recording);
	msgPutsDeco(s, flags);
}

//Get the character to use in a status line. Write its decorations into "*deco"
pub Unt
statusLineNextChar(OUT Decoration* deco, Portal* po) {
	if (po == curPor) {
		*deco = getFullDecoration(HILITE_StatusLine);
		return fillCharsG.stl;
	} else {
		*deco = getFullDecoration(HILITE_StatusLinesInactive);
		return fillCharsG.stlnc;
	}
}

//Return true if redrawing should currently be done.
pub int
redrawing(void) {
	if (disable_redraw_for_testing)
		return 0;
	else
		return (isRedrawingDisabledG == 0 || ignore_redraw_flag_for_testing);
}

//Compute columns for ruler and shown command. 'shownCommandColG' is also used to
//decide what the maximum length of a message on the status line can be.
//If there is a status line for the last portal, 'shownCommandColG' is independent of 'rulerColP'.

#define COL_RULER 17       //columns needed by standard ruler

pub void
computeColumnsForRulerAndCommand(void) {
	int last_has_status = last_stl_height(false) > 0;

	shownCommandColG = 0;
	rulerColP = (rulerWidthG ? rulerWidthG : COL_RULER) + 1;
	//no last status line, adjust shownCommandColG
	if (!last_has_status)
		shownCommandColG = rulerColP;
	if (p_sloc == SHOW_COMM_LAST) {
		shownCommandColG += SHOWCMD_COLS;
		if (last_has_status)       //no need for separating space
			++shownCommandColG;
	}
	shownCommandColG = visibleColsG - shownCommandColG;
	rulerColP = visibleColsG - rulerColP;
	if (shownCommandColG <= 0)      //screen too narrow, will become a mess
		shownCommandColG = 1;
	if (rulerColP <= 0)
		rulerColP = 1;
}

//Return the current cursor column. This is the actual position on the screen. First column is 0.
pub int
screen_screencol(void) {
	return screenCursColG;
}

//Return the current cursor row. This is the actual position on the screen. First row is 0.
pub int
screen_screenrow(void) {
	return screenCursRowG;
}

//Call strAdvanceMultibyte(p) and returns the character.
//If "p" starts with "\x", "\u" or "\U" the hex or unicode value is used.
private Unt
get_encoded_char_adv(OUT S* p) {
	S s = *p;

	if (s[0] == '\\' && (s[1] == 'x' || s[1] == 'u' || s[1] == 'U')) {
		Unt num = 0;
		for (int bytes = s[1] == 'x' ? 1 : s[1] == 'u' ? 2 : 4; bytes > 0; --bytes) {
			*p += 2;
			Unt n = hexhex2nr(*p);
			if (n == UNT)
				return 0;
			num = num * 256 + n;
		}
		*p += 2;
		return num;
	}
	return strAdvanceMultibyte(p);
}

typedef struct {
	Unt* cp;
	Text name;
} CharsTableEntry;

#define CHARSTAB_ENTRY(cp, name) \
	{(cp), {(S)(name), STRLEN_LITERAL(name)}}

private CharsTableEntry fillCharsTable[] = {
	CHARSTAB_ENTRY(&fillCharsG.stl,       "stl"),
	CHARSTAB_ENTRY(&fillCharsG.stlnc,       "stlnc"),
	CHARSTAB_ENTRY(&fillCharsG.vert,       "vert"),
	CHARSTAB_ENTRY(&fillCharsG.fold,       "fold"),
	CHARSTAB_ENTRY(&fillCharsG.foldopen,    "foldopen"),
	CHARSTAB_ENTRY(&fillCharsG.foldclosed,  "foldclose"),
	CHARSTAB_ENTRY(&fillCharsG.foldsep,       "foldsep"),
	CHARSTAB_ENTRY(&fillCharsG.diff,       "diff"),
	CHARSTAB_ENTRY(&fillCharsG.lastline,    "lastline"),
	CHARSTAB_ENTRY(&fillCharsG.tpl_vert,    "tpl_vert"),
	CHARSTAB_ENTRY(&fillCharsG.trunc,       "trunc")
};
private CharsTableEntry listCharTable[] = {
	CHARSTAB_ENTRY(&listCharsG.eol,       "eol"),
	CHARSTAB_ENTRY(&listCharsG.nbsp,       "nbsp"),
	CHARSTAB_ENTRY(&listCharsG.tab2,       "tab"),
	CHARSTAB_ENTRY(&listCharsG.trail,       "trail")
};

private S
field_value_err(OUT ErrBuilder* errb, S fmt, S field) {
	if (!errb->c)
		return u8"";
	eeSnprintf(errb->c, errb->len, _(fmt), field);
	return errb->c;
}

//Handle setting @listchars or @fillchars. "value" points to either the global or the
//portal-local value. "is_listchars" is true for @listchars and false for @fillchars.
//When "apply" is false do not store the flags, only check for errors.
//Assume monocell characters. Return error message, NULL if it's OK.
pub S
set_chars_option(S newVal, Boole isListchars, OUT ErrBuilder* errb){
	int round, i, entries;
	S p;
	S s;
	Unt c1 = 0, c2 = 0, c3 = 0;

	CharsTableEntry* tab;
	if (isListchars) {
		tab = listCharTable;
		CLEAR_FIELD(listCharsG);
		entries = ARRAY_LENGTH(listCharTable);
	} else {
		tab = fillCharsTable;
		entries = ARRAY_LENGTH(fillCharsTable);
	}

	//first round: check for valid value, second round: assign values
	for (round = 0; round < 2; ++round) {
		if (round > 0) {
			//After checking that the value is valid: set defaults.
			if (isListchars) {
				for (i = 0; i < entries; ++i) {
					if (tab[i].cp)
						*(tab[i].cp) = ZERO;
				}
				listCharsG.tab1 = ZERO;
				listCharsG.tab3 = ZERO;
			} else {
				fillCharsG.stl = ' ';
				fillCharsG.stlnc = ' ';
				fillCharsG.vert = ' ';
				fillCharsG.fold = '-';
				fillCharsG.foldopen = '-';
				fillCharsG.foldclosed = '+';
				fillCharsG.foldsep = '|';
				fillCharsG.diff = '-';
				fillCharsG.lastline = '@';
				fillCharsG.tpl_vert = '|';
				fillCharsG.trunc = '>';
			}
		}
		p = newVal;
		while (p[0] != ZERO) {
			for (i = 0; i < entries; ++i) {
				if (!(STRNCMP(
						p, tab[i].name.c, tab[i].name.len) == 0 && p[tab[i].name.len] == ':'
						)
				) {
					continue;
				}

				s = p + tab[i].name.len + 1;

				c2 = c3 = 0;
				if (s[0] == ZERO) {
					return field_value_err(
						OUT errb, e_wrong_number_of_characters_for_field_str, tab[i].name.c
					);
				}
				c1 = get_encoded_char_adv(&s);
				if (bookChar2Cells(c1) > 1)
					return field_value_err(
						OUT errb, e_wrong_character_width_for_field_str, tab[i].name.c
					);
				if (tab[i].cp == &listCharsG.tab2) {
					if (s[0] == ZERO) {
						return field_value_err(
							OUT errb, e_wrong_number_of_characters_for_field_str, tab[i].name.c
						);
					}
					c2 = get_encoded_char_adv(&s);
					if (bookChar2Cells(c2) > 1)
						return field_value_err(
							OUT errb, e_wrong_character_width_for_field_str, tab[i].name.c
						);
					if (!(*s == ',' || *s == ZERO)) {
						c3 = get_encoded_char_adv(&s);
						if (bookChar2Cells(c3) > 1) {
							return field_value_err(
								OUT errb, e_wrong_character_width_for_field_str, tab[i].name.c
							);
						}
					}
				}

				if (*s == ',' || *s == ZERO) {
					if (round > 0) {
						if (tab[i].cp == &listCharsG.tab2) {
							listCharsG.tab1 = c1;
							listCharsG.tab2 = c2;
							listCharsG.tab3 = c3;
						} ei (tab[i].cp)
							*(tab[i].cp) = c1;

					}
					p = s;
					break;
				} else {
					return field_value_err(
						OUT errb, e_wrong_number_of_characters_for_field_str, tab[i].name.c
					);
				}
			}

			if (i == entries)
				return e_invalid_argument;

			if (*p == ',')
				++p;
		}
	}

	return NULL;   //no error
}

//Handle the new value of @fillchars
pub S
drawSetFillChars(S newVal, OUT ErrBuilder* errb){
	return set_chars_option(newVal, false, errb);
}

//Handle the new value of @listchars.
pub S
drawSetListChars(S newVal, OUT ErrBuilder* errb) {
	return set_chars_option(newVal, true, errb);
}

//Function given to expandGeneric() to obtain possible arguments of the @fillchars
pub S
get_fillchars_name(Expand *, int idx) {
	if (idx < 0 || idx >= (int)ARRAY_LENGTH(fillCharsTable))
		return NULL;
	return fillCharsTable[idx].name.c;
}

//Function given to expandGeneric() to obtain possible arguments of the @listchars
pub S
get_listchars_name(Expand *, int idx) {
	if (idx < 0 || idx >= (int)ARRAY_LENGTH(listCharTable))
		return NULL;

	return listCharTable[idx].name.c;
}

//Check the values of @listchars and @fillchars.
//Return an untranslated error messages if any of them is invalid, NULL otherwise.
pub S
check_chars_options(S newVal) {
	ErrBuilder errb = {};
	if (drawSetListChars(newVal, &errb))
		return e_conflicts_with_value_of_listchars;
	if (drawSetFillChars(newVal, &errb))
		return e_conflicts_with_value_of_fillchars;
	return NULL;
}

//}}}
//{{{high level

//Code for updating all the portals on the screen.
//
//drawUpdateScreen() is the main function. It updates all portals and status lines.
//It is called form the main loop when mustRedrawG is non-zero. It may be
//called from other places when an immediate screen update is needed.
//
//The part of the book that is displayed in a portal is set with:
//- topLine (first buffer line in portal)
//- topFill (filler lines above the first line)
//- leftCol (leftmost cell in portal),
//- skipCol (skipped cells of first line)
//
//Commands that only move the cursor around in a portal, do not need to take
//action to update the display.  The main loop will check if topLine is
//valid and update it (scroll the portal) when needed.
//
//Commands that scroll a portal change topLine and must call
//check_cursor() to move the cursor into the visible part of the portal, and
//call redraw_later(UPD_VALID) to have the portal displayed by drawUpdateScreen() later.
//
//Commands that change text in the buffer must call haulChangedBytes() or haulChangedLines() to mark the
//area that changed and will require updating later. The main loop will call drawUpdateScreen(),
//which will update each portal that shows the changed buffer. This assumes text above the change
//can remain displayed as it is.  Text after the change may need updating for scrolling, folding
//and syntax hiliting.
//
//Commands that change how a portal is displayed (e.g., setting 'list') or
//invalidate the contents of a portal in another way (e.g., change fold
//settings), must call redraw_later(UPD_NOT_VALID) to have the whole portal
//redisplayed by drawUpdateScreen() later.
//
//Commands that change how a buffer is displayed (e.g., setting 'tabstop') must call
//drawCurBookLater(UPD_NOT_VALID) to have all the portals for the
//buffer redisplayed by drawUpdateScreen() later.
//
//Commands that change hiliting and possibly cause a scroll too must call
//redraw_later(UPD_SOME_VALID) to update the whole portal but still use scrolling to avoid
//redrawing everything.  But the length of displayed lines must not change, use UPD_NOT_VALID then.
//
//Commands that move the portal position must call redraw_later(UPD_NOT_VALID).
//TODO: should minimize redrawing by scrolling when possible.
//
//Commands that change everything (e.g., resizing the screen) must call
//redraw_all_later(UPD_NOT_VALID) or redraw_all_later(UPD_CLEAR).
//
//Things that are handled indirectly:
//- When messages scroll the screen up, msg_scrolled will be set and drawUpdateScreen() called to
// redraw

private FoldInfo portFoldS;   //info for folds

//Based on the current value of curPor->topLine, transfer a screenful
//of stuff from Filemem to glif[], and update curPor->bottomLine.
//Return OK when the screen was updated, FAIL if it was not done.
pub int
drawUpdateScreen(Unt type_arg) {
	Unt type = type_arg;
	Portal* po;
	static Boole did_intro = false;
	Boole no_update = false;
	int save_pum_will_redraw = pum_will_redraw;

	//Don't do anything if the screen structures are (not yet) valid.
	if (!screen_valid(true))
		return FAIL;

	if (type == UPD_VALID_NO_UPDATE) {
		no_update = true;
		type = 0;
	}

	{
	//Before updating the screen, notify any listeners of changed text.
	Book* book;
	FOR_ALL_BOOKS(book)
		haulInvokeListenersOnChangedText(book);
	}

	//May have postponed updating diffs.
	if (diffNeedsRedrawG)
		diff_redraw(true);

	if (mustRedrawG) {
		if (type < mustRedrawG)       //use maximal type
			type = mustRedrawG;

		//mustRedrawG is reset here, so that when we run into some weird reason to redraw while
		//busy redrawing (e.g., asynchronous scrolling), or whUpdateTopline() in updatePortal()
		//will cause a scroll, the screen will be redrawn later or in updatePortal().
		mustRedrawG = 0;
	}

	//May need to update lines[].
	if (curPor->validLines == 0 && type < UPD_NOT_VALID)
		type = UPD_NOT_VALID;

	//Postpone the redrawing when it's not needed and when being called recursively.
	if (!redrawing() || updatingScreenG) {
		redraw_later(type);      //remember type for next time
		mustRedrawG = type;
		if (type > UPD_INVERTED_ALL)
			curPor->validLines = 0;   //don't use lines[].height now
		return FAIL;
	}
	updatingScreenG = true;

	//Update popupMaskG if needed. This may set redrawTop and redrawBott in some portals.
	may_update_popup_mask(type);

	++display_tick;       //let syntax code know we're in a next round of display updating
	if (no_update)
		avoidLineInsertionS = true;

	//if the screen was scrolled up when displaying a message, scroll it down
	if (msg_scrolled) {
		mustClearCommlineG = true;
		if (type != UPD_CLEAR) {
			if (msg_scrolled > visibleRowsG - 5) {       //redrawing is faster
				type = UPD_NOT_VALID;
				screenclear2(false);
			} else {
				drawCheckShouldBeDelay(false);
				if (drawInsertLines(0, 0, msg_scrolled, (int)visibleRowsG, 0, NULL) == FAIL) {
					type = UPD_NOT_VALID;
					screenclear2(false);
				}
				FOR_ALL_PORTALS(po) {
					if (msg_scrolled > -1 && po->windowRow < msg_scrolled) {
						if (po->windowRow + po->height > (Unt)msg_scrolled
								&& po->redrawType < UPD_REDRAW_TOP
								&& po->validLines > 0
								&& po->topLine == po->lines[0].bookLnum
						){
							po->rowsToUpdate = msg_scrolled - po->windowRow;
							po->redrawType = UPD_REDRAW_TOP;
						} else {
							po->redrawType = UPD_NOT_VALID;
							if (po->windowRow + po->height + STATUS_HEIGHT <= (Unt)msg_scrolled)
								po->statusLineNeedsRedraw = true;
						}
					}
				}
				if (!no_update)
					redrawCommlineG = true;
			}
			needRedrawTabpanelG = true;
		}
		msg_scrolled = 0;
		need_wait_return = false;
	}

	//reset commlineRowG now (may have been changed temporarily)
	compute_cmdrow();

	//Check for changed highlighting
	//if (need_highlight_changed)
	//  highlight_changed();

	if (type == UPD_CLEAR) { //first clear screen
		screenclear();        //will reset mustClearCommlineG
		type = UPD_NOT_VALID;
		//mustRedrawG may be set indirectly, avoid another redraw later
		mustRedrawG = 0;
	}

	if (mustClearCommlineG)      //going to clear commline (done below)
		drawCheckShouldBeDelay(false);

	//Only start redrawing if there is really something to do.
	if (type == UPD_INVERTED)
		update_curswant();
	if (curPor->redrawType < type
		&& !((type == UPD_VALID
					&& curPor->lines[0].isValid
					&& curPor->topFill == curPor->topFillOld
					&& curPor->bottFill == curPor->bottFillOld
					&& curPor->topLine == curPor->lines[0].bookLnum
				)
				|| (
					type == UPD_INVERTED
					&& visIsActiveG
					&& curPor->prevVisualEnd == curPor->cursor.lnum
					&& curPor->prevVisualMode == visModeG
					&& (curPor->cacheState & VALID_VIRTCOL)
					&& curPor->oldCursWant == curPor->cursWant
				)
			)
	) {
		curPor->redrawType = type;
	}

	if (needRedrawTabpanelG || type >= UPD_NOT_VALID)
		draw_tabpanel(uiGetIsTabpanelRight());

	//Correct stored syntax hiliting info for changes in each displayed book. Each book must only
	//be done once.
	FOR_ALL_PORTALS(po) {
		if (po->book->needsRedraw) {
			Portal* wwp;

			//Check if we already did this book
			for (wwp = firstPor; wwp != po; wwp = wwp->next) {
				if (wwp->book == po->book)
					break;
			}
		}
	}

	if (pum_redraw_in_same_position())
		//Avoid flicker if the popup menu is going to be redrawn in the same position.
		pum_will_redraw = true;

	//Go from top to bottom through the portals, redrawing the ones that need it
	Boole didUpdateOnePortal = false;
	screenSearchP.rm.regprog = NULL;
	FOR_ALL_PORTALS(po) {
		if (po->redrawType != 0) {
			cursor_off();
			updatePortal(po, OUT &didUpdateOnePortal);
		}

		//redraw status line after the portal to minimize cursor movement
		if (po->statusLineNeedsRedraw) {
			cursor_off();
			redrawPortalStatusLine(po, true); //any popup menu will be redrawn below
		}
	}
	end_search_hl();

	//May need to redraw the popup menu.
	pum_will_redraw = save_pum_will_redraw;
	pum_may_redraw();

	//Reset needsRedraw flags.  Going through all portals is probably faster
	//than going through all buffers (there could be many buffers).
	FOR_ALL_PORTALS(po)
		po->book->needsRedraw = false;

	//Display popup portals on top of the portals and command line.
	update_popups(updatePortal);

	updatingScreenG = false;

	//Clear or redraw the command line.  Done last, because scrolling may
	//mess up the command line.
	if (mustClearCommlineG || redrawCommlineG || redrawModeG)
		showmode();

	if (no_update)
		avoidLineInsertionS = false;

	//May put up an introductory message when not editing a file
	if (!did_intro)
		maybe_intro_message();
	did_intro = true;

	return OK;
}

//Redraw the status line of portal po.
//
//If inversion is possible we use it. Else '=' characters are used.
//If "ignore_pum" is true, also redraw statusline when the popup menu is displayed.
pub void
redrawPortalStatusLine(Portal* po, Boole ignore_pum) {
	Decoration deco;
	static Boole busy = false;

	//It's possible to get here recursively if the @statusline expression (indirectly)
	//invokes ";redrawstatus". Simply ignore the call then.
	if (busy)
		return;
	busy = true;

	int row = statusline_row(po);

	po->statusLineNeedsRedraw = false;
	if (!redrawing() //don't update status line when popup menu is visible and may be drawn over
						 //it, unless it will be redrawn later
		|| (!ignore_pum && pum_visible())
	) { //Don't redraw right now, do it later.
		po->statusLineNeedsRedraw = true;
	} ei (po->o.statusLine) { //redraw custom status line
		statusLineCustom(po);
	} else {
		Unt fillchar = statusLineNextChar(OUT &deco, po);
		drawGetTranslatedBookName(po->book);
		S p = nameBuffG;
		int plen = (int)STRLEN(p);

		if ((bookIsHelp(po->book)
				|| po->isPreview
				|| bookWasChanged(po->book)
				|| !po->book->o.modifiable)
			&& plen < MAXPATHL - 1
		){
			*(p + plen++) = ' ';   //replace ZERO with space
			*(p + plen) = ZERO;
		}
		if (bookIsHelp(po->book))
			plen += eeSnprintf(p + plen, MAXPATHL - plen, "%s", _("[Help]"));
		if (po->isPreview)
			plen += eeSnprintf(p + plen, MAXPATHL - plen, "%s", _("[Preview]"));
		if (bookWasChanged(po->book)) {
			plen += eeSnprintf(p + plen, MAXPATHL - plen, "[+]");
		}
		if (!po->book->o.modifiable)
			plen += eeSnprintf(p + plen, MAXPATHL - plen, "[-]");

		int this_ru_col = rulerColP - (visibleColsG - po->width);
		int n = (po->width + 1) / 2;//scratch value
		if (this_ru_col < n)
			this_ru_col = n;
		if (this_ru_col <= 1) {
			p = u8"<";      //No room for file name!
			plen = 1;
		} else {
			//Count total number of display cells.
			plen = mb_string2cells(p, -1);

			//Find first character that will fit. Going from start to end is much faster.
			int i;
			for (i = 0; p[i] != ZERO && plen >= this_ru_col - 1; i += utfCharLen(p + i))
				plen -= mb_ptr2cells(p + i);
			if (i > 0) {
				p = p + i - 1;
				*p = '<';
				++plen;
			}
		}
		drawText(p, row, po->windowCol, deco.flags);
		fillRowsWithTwoChars(
			row, row + 1, plen + po->windowCol, this_ru_col + po->windowCol, fillchar, fillchar, deco
		);

		int nameBufflen;
		if ((nameBufflen = drawGetKeymapStr(po, OUT nameBuffTextG)) > 0
				&& (this_ru_col - plen) > (nameBufflen + 1)
		) {
			drawText(
				nameBuffG, row, (int)(this_ru_col - nameBufflen - 1 + po->windowCol), deco.flags
			);
		}

		ruler(po, true);

		//Draw the 'showcmd' information if 'showcmdloc' == "statusline".
		if (p_sloc == SHOW_COMM_STATUSLINE) {
			n = this_ru_col - plen - 2;   //perform the calculation here so we only do it once
			int width = MIN(10, n);

			if (width > 0) {
				drawTextLen(
					showcmd_buf, width, row, po->windowCol + this_ru_col - width - 1, deco.flags
				);
			}
		}
	}

	//May need to draw the character below the vertical separator.
	if (po->vsepWidth != 0 && redrawing()) {
		Unt fillchar = stl_connected(po)
			? statusLineNextChar(OUT &deco, po) : fillchar_vsep(OUT &deco);
		screen_putchar(fillchar, row, P_ENDCOL(po), deco.flags);
	}
	busy = false;
}

//Redraw the status line according to 'statusline' and take care of any errors encountered.
private void
statusLineCustom(Portal* po) {
	static Boole busy = false;

	//Do not recurse. This can happen when the statusline contains an expr that triggers a redraw
	if (busy)
		return;
	busy = true;
	statusLineOrRuler(po, false);
	busy = false;
}

//Show current status info in ruler and various other places
//If always is false, only show ruler if position has changed.
pub void
drawShowRuler(Boole always) {
	if (!always && !redrawing())
		return;
	if (pum_visible()) {
		//Don't redraw right now, do it later.
		curPor->statusLineNeedsRedraw = true;
		return;
	}
	if (curPor->o.statusLine)
		statusLineCustom(curPor);
	else
		ruler(curPor, always);

	if (needRedrawTabpanelG)
		draw_tabpanel(uiGetIsTabpanelRight());
}

//Update all portals into the current book.
pub void
drawUpdateCurBook(Unt type) {
	drawCurBookLater(type);
	drawUpdateScreen(type);
}

//Copy "text" to glif using "deco". Return the next screen column.
private int
text_to_screenline(Portal* po, S text, int col) {
	int off = (int)(currScreenLineP - glifP);

	Unt characterCombiner[MAX_COMBINED_SYMBOLS];
	int idx = off + col;

	//Store multibyte characters in glifP[] et al. correctly.
	for (S p = text; p[0] != ZERO; ) {
		int cells = mb_ptr2cells(p);
		int c_len = utfCharLen(p);
		if (col + cells > (int)po->width)
			break;
		mP.glif[idx] = *p;
		int u8c = utfc_ptr2char(p, characterCombiner);
		if (*p < 0x80 && characterCombiner[0] == 0) {
			composedP[idx] = 0;
		} else {
			//Non-basic multilingual plane character: display as ? or fullwidth ?.
			composedP[idx] = u8c;
			for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
				composingP[MAX_COMBINED_SYMBOLS*idx + i] = characterCombiner[i];
				if (characterCombiner[i] == 0)
					break;
			}
		}
		if (cells > 1)
			mP.glif[idx + 1] = 0;
		col += cells;
		idx += cells;
		p += c_len;
	}
	return col;
}

//Copy "buf[len]" to glif["off"] and set decoration flags to "flags".
private void
copyTextWithDecos(int off, S buf, int len, VTermDeco flags) {
	MEMMOVE(mP.glif + off, buf, (Unt)len);
	memset(composedP + off, 0, sizeof(Unt) * (Unt)len);
	for (int i = 0; i < len; ++i)
		mP.deco[off + i].flags = flags;
}

//Get the line number relative to the current cursor position, i.e. the
//difference between line number and cursor position. Only look for lines that
//can be visible, folded lines don't count.
private LineNr
visibleLineDistanceFromCursor(Portal* po, LineNr lnum) {
	LineNr cursor = po->cursor.lnum;

	if (!hasAnyFolding(po))
		return lnum - cursor;

	LineNr retval = 0;
	if (lnum > cursor) {
		while (lnum > cursor) {
			(void)getFoldsPortal(po, lnum, OUT &lnum, NULL, true, NULL);
			//if lnum and cursor are in the same fold, now lnum <= cursor
			if (lnum > cursor)
				retval++;
			lnum--;
		}
	} ei (lnum < cursor) {
		while (lnum < cursor) {
			(void)getFoldsPortal(po, lnum, NULL, OUT &lnum, true, NULL);
			//if lnum and cursor are in the same fold, now lnum >= cursor
			if (lnum < cursor)
				retval--;
			lnum++;
		}
	}
	//ei (lnum == cursor)
	//    retval = 0;
	return retval;
}

//Display one folded line.
private void
drawFoldedLine(Portal* po, Long foldCount, FoldInfo* foldinfo, LineNr lnum, int row){
	Byte buf[1];
	Pos *top, *bot;
	LineNr lnume = lnum + foldCount - 1;
	int off = mP.lineStart[lnum];

	//Build the fold line:
	//1. Add the commPortTypeG for the command-line portal
	//2. Add the 'number' or 'relativenumber' column
	//3. Compose the text
	//4. Add the text
	//5. set hiliting for the Visual area an other text
	int col = 0;

	//1. Add the commPortTypeG for the command-line portal
	if (po == commPortPortG) {
		mP.glif[off] = commPortTypeG;
		mP.deco[off].flags = getDecoFlags(HILITE_None);
		mP.composed[off] = 0;
		++col;
	}

# define RL_MEMSET(p, v, l) \
	do { \
	for (int ri = 0; ri < l; ++ri) \
		mP.deco[off + (p) + ri].flags = v; \
	} while (0)

	//Set all decorations of the 'relativenumber' column and the text
	RL_MEMSET(col, getDecoFlags(HILITE_FoldedLine), (int)po->width - col);

	//If signs are being displayed, add a space
	if (po->o.signColumn) {
		int len = po->width - col;
		if (len > 0) {
			if (len > 1)
				len = 1;
			copyTextWithDecos(off + col, u8" ", len, getDecoFlags(HILITE_FoldedLine));
			col += len;
		}
	}

	//3. Add the relative line number column
	int len = po->width - col;
	if (len > 0) {
		int w = COL_PROLOGUE_WIDTH;
		char* fmt = "%*ld ";

		if (len > w + 1)
			len = w + 1;

		//'relativenumber', don't use negative numbers
		Long num = labs((Long)visibleLineDistanceFromCursor(po, lnum));
		if (num == 0) {
			num = lnum;
			fmt = "%-*ld ";
		}

		eeSnprintf(buf, sizeof(buf), fmt, w, num);
		copyTextWithDecos(off + col, buf, len, getDecoFlags(HILITE_FoldedLine));
		col += len;
	}

	//4. Compose the folded-line string with 'foldtext', if set.
	S text = get_foldtext(po, lnum, lnume, foldinfo, buf);

	int txtcol = col;   //remember where text starts

	//5. move the text to currScreenLineP.  Fill up with "fold" from @fillchars.
	//   Right-left text is put in columns 0 - number-col, normal text is put
	//   in columns number-col - portal-width.
	col = text_to_screenline(po, text, col);

	//Fill the rest of the line with the fold filler
	while (col < (int)po->width) {
		int c = fillCharsG.fold;
		if (c >= 0x80) {
			composedP[off + col] = c;
			composingP[MAX_COMBINED_SYMBOLS*(off + col)] = 0;
			glifP[off + col] = 0x80; //avoid storing zero
		} else {
			composedP[off + col] = 0;
			glifP[off + col] = c;
		}
		col++;
	}

	if (text != buf)
		eeglFree(text);

	//6. set hiliting for the Visual area an other text.
	//If all folded lines are in the Visual area, hilite the line.
	if (visIsActiveG && po->book == curPor->book) {
		if (LTOREQ_POS(curPor->cursor, visStartG)) {
			//Visual is after curPor->cursor
			top = &curPor->cursor;
			bot = &visStartG;
		} else {
			//Visual is before curPor->cursor
			top = &visStartG;
			bot = &curPor->cursor;
		}
		if (lnum >= top->lnum
			&& lnume <= bot->lnum
			&& (visModeG != 'v'
				|| ((lnum > top->lnum || (lnum == top->lnum && top->col == 0))
						&& (lnume < bot->lnum
						   || (lnume == bot->lnum && (bot->col) >= memGetBookLen(po->book, lnume))))
				)
		) {
			if (visModeG == Ctrl_V) {
				//Visual block mode: hilite the chars part of the block
				if (po->oldCursorFcol + txtcol < (ColNr)po->width) {
					if (po->oldCursorLcol != MAXCOL && po->oldCursorLcol + txtcol < (ColNr)po->width)
						len = po->oldCursorLcol;
					else
						len = po->width - txtcol;
					RL_MEMSET(
						po->oldCursorFcol + txtcol, getDecoFlags(HILITE_VisualMode),
						len - (int)po->oldCursorFcol
					);
				}
			} else {
				//Set all decorations of the text
				RL_MEMSET(txtcol, getDecoFlags(HILITE_VisualMode), (int)po->width - txtcol);
			}
		}
	}

	flushLine((PosNoVirt){row + po->windowRow, po->windowCol}, po->width, po->width, -1, 0);

	//Update cursorLineHeight and isCursorLineFolded if the cursor line was
	//updated (saves a call to plines() later).
	if (po == curPor && lnum <= curPor->cursor.lnum && lnume >= curPor->cursor.lnum) {
		curPor->cursorLineRow = row;
		curPor->cursorLineHeight = 1;
		curPor->isCursorLineFolded = true;
		curPor->cacheState |= (VALID_CHEIGHT|VALID_CROW);
	}
}

//Main function for drawing
private void
drawPortal(Portal* po, UpdatePortalInfo u) {
	Book* book = po->book;
	LineNr lnum = po->topLine;   //first line shown in portal
	static Boole recursive = false;   //being called recursively

	Boole finishedLastLine = false;
	//Update all the portal rows.
	int idx = 0;      //first entry in lines[].height
	int row = 0;
	int srow = 0;

//remember what happened to the previous line, to know if
//check_visual_highlight() can be used
#define DID_NONE 1   //didn't update a line
#define DID_LINE 2   //updated a normal line
#define DID_FOLD 3   //updated a folded line

	Unt didUpdate = DID_NONE;
	int j;
	for (;;) {
		//stop updating when reached the end of the portal (check for _past_
		//the end of the portal is at the end of the loop)
		if (row == (int)po->height) {
			finishedLastLine = true;
			break;
		}

		//stop updating when hit the end of the file
		if (lnum > book->mem.lineCount) {
			u.eof = true;
			break;
		}

		//Remember the starting row of the line that is going to be dealt
		//with. It is used further down when the line doesn't fit.
		srow = row;
		Long foldCount;

		//Update a line when it is in an area that needs updating, when it has changes or lines[idx]
		//is invalid. "bot_start" may be halfway a wrapped line after using deleteLinesFromPortal(),
		//check if the current line includes it. When syntax folding is being used, the saved syntax
		//states will already have been updated, we can't see where the syntax state is
		//the same again, just update until the end of the portal.
		if (row < u.topEnd
			|| (row >= u.midStart && row < u.midEnd)
			|| u.topToMod
			|| idx >= po->validLines
			|| (row + po->lines[idx].height > u.botStart)
			|| (u.modTop != 0
				&& (lnum == u.modTop
					 || (lnum >= u.modTop
						   && (lnum < u.modBot
						        || didUpdate == DID_FOLD
						        //match in fixed position might need redraw if lines were
						        //inserted or deleted
						        || (po->firstMatch && book->needsRedraw && book->lineCountDiff != 0)
						      )
						)
					)
				)
			|| (po->o.cursorLine && lnum == po->cursor.lnum)
			|| lnum == po->lastCursorLine
		){
			if (lnum == u.modTop)
				u.topToMod = false;

			//When at start of changed lines: May scroll following lines up or down to minimize
			//redrawing. Don't do this when the change continues until the end.
			//Don't scroll when redrawing the top, scrolled already above.
			if (lnum == u.modTop && u.modBot != MAXLNUM && row >= u.topEnd) {
				int old_rows = 0;
				int new_rows = 0;
				int xtra_rows;
				LineNr l;
				int i;

				//Count the old number of portal rows, using lines[], which
				//should still contain the sizes for the lines as they are currently displayed.
				for (i = idx; i < po->validLines; ++i) {
					//Only valid lines have a meaningful bookLnum. Invalid
					//lines are part of the changed area.
					if (po->lines[i].isValid && po->lines[i].bookLnum == u.modBot)
						break;
					old_rows += po->lines[i].height;
					if (po->lines[i].isValid && po->lines[i].lastBookLnum + 1 == u.modBot) {
						//Must have found the last valid entry above modBot.
						//Add following invalid entries.
						++i;
						while (i < po->validLines && !po->lines[i].isValid)
						  old_rows += po->lines[i++].height;
						break;
					}
				}

				if (i >= po->validLines) {
					//We can't find a valid line below the changed lines, need to redraw until the
					//end of the portal. Inserting/deleting lines has no use.
					u.botStart = 0;
				} else {
					//Able to count old number of rows: Count new portal rows, and may
					//insert/delete lines
					j = idx;
					for (l = lnum; l < u.modBot; ++l) {
						if (getFoldsPortal(po, l, NULL, OUT &l, true, NULL))
							++new_rows;
						else {
							if (l == po->topLine) {
								int n = plines_win_nofill(po, l, false) + po->topFill;
								n -= adjust_plines_for_skipcol(po);
								if (n > (int)po->height)
									n = (int)po->height;
								new_rows += n;
							} else
								new_rows += plines_win(po, l, true);
						}
						++j;
						if (new_rows > (int)po->height - row - 2) {
							//it's getting too much, must redraw the rest
							new_rows = 9999;
							break;
						}
					}
					xtra_rows = new_rows - old_rows;
					if (xtra_rows < 0) {
						//May scroll text up. If there is not enough remaining text or scrolling
						//fails, must redraw the rest. If scrolling works, must redraw the text
						//below the scrolled text.
						if (row - xtra_rows >= (int)po->height - 2)
						  u.modBot = MAXLNUM;
						else {
						  drawCheckShouldBeDelay(false);
						  if (deleteLinesFromPortal(po, row, -xtra_rows, false, false, 0) == FAIL)
						     u.modBot = MAXLNUM;
						  else
						     u.botStart = po->height + xtra_rows;
						}
					} ei (xtra_rows > 0) {
						//May scroll text down. If there is not enough
						//remaining text of scrolling fails, must redraw the rest.
						if (row + xtra_rows >= (int)po->height - 2)
						  u.modBot = MAXLNUM;
						else {
						  drawCheckShouldBeDelay(false);
						  if (insertLinesIntoPortal(po, row + old_rows, xtra_rows, false, false)
						      == FAIL
						  )
						     u.modBot = MAXLNUM;
						  ei (u.topEnd > row + old_rows)
						     //Scrolled the part at the top that requires updating down.
						     u.topEnd += xtra_rows;
						}
					}

					//When not updating the rest, may need to move lines[] entries.
					if (u.modBot != MAXLNUM && i != j) {
						if (j < i) {
						  int x = row + new_rows;

						  //move entries in lines[] upwards
						  for (;;) {
						     //stop at last valid entry in lines[]
						     if (i >= po->validLines) {
						        po->validLines = j;
						        break;
						     }
						     po->lines[j] = po->lines[i];
						     //stop at a line that won't fit
						     if (x + (int)po->lines[j].height > (int)po->height) {
						        po->validLines = j + 1;
						        break;
						     }
						     x += po->lines[j++].height;
						     ++i;
						  }
						  if (u.botStart > x)
						     u.botStart = x;
						} else { //j > i
						  //move entries in lines[] downwards
						  j -= i;
						  po->validLines += j;
						  if (po->validLines > (int)po->height)
						     po->validLines = po->height;
						  for (i = po->validLines; i - j >= idx; --i)
						     po->lines[i] = po->lines[i - j];

						  //The lines[] entries for inserted lines are
						  //now invalid, but height may be used above. Reset to zero.
						  while (i >= idx) {
						     po->lines[i].height = 0;
						     po->lines[i--].isValid = false;
						  }
						}
					}
				}
			}

			//When lines are folded, display one line for all of them.
			//Otherwise, display normally (can be several display lines due to wrapping).
			foldCount = foldedCount(po, lnum, OUT &portFoldS);
			if (foldCount != 0) {
				drawFoldedLine(po, foldCount, &portFoldS, lnum, row);
				++row;
				--foldCount;
				po->lines[idx].isFolded = true;
				po->lines[idx].lastBookLnum = lnum + foldCount;
				didUpdate = DID_FOLD;
			} ei (idx < po->validLines
				&& po->lines[idx].isValid
				&& po->lines[idx].bookLnum == lnum
				&& lnum > po->topLine
				&& !PORTAL_IS_POPUP(po)
				&& srow + po->lines[idx].height > (int)po->height
				&& diff_check_fill(po, lnum) == 0
			) {
				//This line is not going to fit. Don't draw anything here, will draw "@  " lines below
				row = po->height + 1;
			} else {
				prepare_search_hl(po, &screenSearchP, lnum);
				//Display one line.
				row = drawLineOnScreen(po, lnum, srow, po->height, 0);

				po->lines[idx].isFolded = false;
				po->lines[idx].lastBookLnum = lnum;
				didUpdate = DID_LINE;
			}

			po->lines[idx].bookLnum = lnum;
			po->lines[idx].isValid = true;

			//Past end of the portal or end of the portal. Note that after resizing po->height may
			//end up too big. That's a problem elsewhere, but we prevent a crash here.
			if (row > (int)po->height || row + po->windowRow >= visibleRowsG) {
				//we may need the size of that too Long line later on
				po->lines[idx].height = plines_win(po, lnum, true);
				++idx;
				break;
			}
			po->lines[idx].height = row - srow;
			++idx;
			lnum += foldCount + 1;
		} else {
			//redraw only the number column. If:
			//- 'number' is set and below inserted/deleted lines, or
			//- 'relativenumber' is set and cursor moved vertically,
			//the text doesn't need to be redrawn, but the number column does.
			if ((u.modTop != 0 && lnum >= u.modBot && book->needsRedraw
						&& book->lineCountDiff != 0
				) || (po->lastCursorLnumRnu != po->cursor.lnum)
			) {
				foldCount = foldedCount(po, lnum, OUT &portFoldS);
				if (foldCount != 0)
					drawFoldedLine(po, foldCount, &portFoldS, lnum, row);
				else
					(void)drawLineOnScreen(po, lnum, srow, po->height, po->lines[idx].height);
			}

			//This line does not need to be drawn, advance to the next one.
			row += po->lines[idx++].height;
			if (row > (int)po->height)   //past end of screen
				break;
			lnum = po->lines[idx - 1].lastBookLnum + 1;
			didUpdate = DID_NONE;
		}

		if (lnum > book->mem.lineCount) {
			u.eof = true;
			break;
		} ei (idx >= visibleRowsG)
			//Safety check: if any of the height values is wrong, we might go over the end of lines[]
			break;
	}

	//End of loop over all portal lines.

	//Now that the portal has been redrawn with the old and new cursor line, update lastCursorLine.
	po->lastCursorLine = po->o.cursorLine ? po->cursor.lnum : 0;
	po->lastCursorLnumRnu = po->cursor.lnum;

	if (idx > po->validLines)
		po->validLines = idx;

	//If we didn't hit the end of the file, and we didn't finish the last
	//line we were working on, then the line didn't fit.
	po->emptyRowCount = 0;
	po->fillerRowCount = 0;
	if (!u.eof && !finishedLastLine) {
		if (lnum == po->topLine) {
			//Single line that does not fit! Don't overwrite it, it can be edited.
			po->bottomLine = lnum + 1;
		} ei (diff_check_fill(po, lnum) >= (int)po->height - srow) {
			//Portal ends in filler lines.
			po->bottomLine = lnum;
			po->fillerRowCount = po->height - srow;
		} ei (PORTAL_IS_POPUP(po)) {
			//popup line that doesn't fit is left as-is
			po->bottomLine = lnum;
		} else {
			drawVoidAtPortalEnd(po, fillCharsG.lastline, ' ', true, srow, po->height, HILITE_None);
			po->bottomLine = lnum;
		}
	} else {
		drawVerticalSeparator(po, row);
		if (u.eof) {     //we hit the end of the file
			po->bottomLine = book->mem.lineCount + 1;
			j = diff_check_fill(po, po->bottomLine);
			if (j > 0 && !po->bottFill) {
				//Display filler lines at the end of the file.
				Unt filler = (bookChar2Cells(fillCharsG.diff) > 1) ? '-' : fillCharsG.diff;
				if (row + j > (int)po->height)
					j = po->height - row;
				drawVoidAtPortalEnd(po, filler, filler, true, row, row + (int)j, HILITE_DiffDeleted);
				row += j;
			}
		}
		po->bottomLine = lnum;

		//Make sure the rest of the screen is blank.
		//write the " " character to rows that aren't part of the file.
		drawVoidAtPortalEnd(po, ' ', ' ', false, row, po->height, HILITE_None);
  }

	//Reset the type of redrawing required, the portal has been updated.
	po->redrawType = 0;
	po->topFillOld = po->topFill;
	po->bottFillOld = po->bottFill;

	//There is a trick with bottomLine. If we invalidate it on each change that might modify it,
	//this will cause a lot of expensive calls to plines() in whUpdateTopline() each time.
	//Therefore the value of bottomLine is often approximated, and this value is used to
	//compute the value of topLine. If the value of bottomLine was wrong, check that the value of
	//topLine is correct (cursor is on the visible part of the text).  If it's not, we need to
	//redraw again. Mostly this just means scrolling up a few lines, so it doesn't look too bad.
	//Only do this for the current portal (where changes are relevant).
	po->cacheState |= VALID_BOTLINE;
	if (po == curPor && po->bottomLine != u.oldBottLine && !recursive) {
		recursive = true;
		curPor->cacheState &= ~VALID_TOPLINE;
		whUpdateTopline();   //may invalidate bottomLine again

		//New redraw either due to updated topline, wcol fix or reset skipcol.
		if (po->redrawType != 0) {
			//Don't update for changes in buffer again.
			Boole needsRedrawSaved = curBook->needsRedraw;
			curBook->needsRedraw = false;
			j = curBook->lineCountDiff;
			curBook->lineCountDiff = 0;
			curs_columns(true);
			Boole didUpdateOnePortal = false;
			updatePortal(curPor, OUT &didUpdateOnePortal);
			curBook->needsRedraw = needsRedrawSaved;
			curBook->lineCountDiff = j;
		}
		//Other portals might have redrawType raised in whUpdateTopline().
		mustRedrawG = 0;

		Portal* cPo;
		FOR_ALL_PORTALS(cPo) {
			if (cPo->redrawType > mustRedrawG)
				mustRedrawG = cPo->redrawType;
		}
		recursive = false;
	}
}

//Update a single portal.
//
//This may cause the portals below it also to be redrawn (when clearing the
//screen or scrolling lines).
//
//How the portal is redrawn depends on po->redrawType. Each type also implies the one below it.
//UPD_NOT_VALID     redraw the whole portal
//UPD_SOME_VALID    redraw the whole portal but do scroll when possible
//UPD_REDRAW_TOP    redraw the top rowsToUpdate portal lines, otherwise like UPD_VALID
//UPD_INVERTED      redraw the changed part of the Visual area
//UPD_INVERTED_ALL  redraw the whole Visual area
//UPD_VALID         1. scroll up/down to adjust for a changed topLine
//                  2. update lines at the top when scrolled down
//                  3. redraw changed text:
//                    - if po->book->needsRedraw set, update lines between
//                      needsRedrawTop and needsRedrawBott.
//                    - if po->redrawTop non-zero, redraw lines between
//                      po->redrawTop and po->redrawBott.
//                    - continue redrawing when syntax status is invalid.
//                  4. if scrolled up, update lines at the bottom.
//This results in three areas that may need updating:
//top:  from first row to topEnd (when scrolled down)
//mid:  from midStart to midEnd (update inversion or changed text)
//bott: from botStart to last row (when scrolled up)
private void
updatePortal(Portal* po, OUT Boole* didUpdateOnePortal) {
	Book* book = po->book;
	int topEnd = 0; //Below last row of the top area that needs updating.
						//0 when no top area updating.
	int midStart = 999;//first row of the mid area that needs
						    //updating. 999 when no mid area updating.
	int midEnd = 0; //Below last row of the mid area that needs updating.
						//0 when no mid area updating.
	int bot_start = 999;//first row of the bot area that needs
						    //updating. 999 when no bot area updating
	int scrolled_down = false; //true when scrolled down when topLine got smaller a bit
	Boole top_to_mod = false;

	int row;      //current portal row to display
	LineNr lnum;  //current buffer lnum to display
	int idx;      //current index in lines[]

	Boole eof = false;   //if true, we have hit the end of the file
	Long j;
	LineNr oldBottLine = po->bottomLine;

	//This needs to be done only for the first portal when drawUpdateScreen() is called.
	if (!*didUpdateOnePortal) {
		*didUpdateOnePortal = true;
		start_search_hl();
	}

	int type = po->redrawType;

	if (type == UPD_NOT_VALID) {
		po->statusLineNeedsRedraw = true;
		po->validLines = 0;
	}

	//Portal frame is zero-height: nothing to draw.
	if (po->height == 0 || (po->frame->width == STATUS_HEIGHT && !portalIsPopup(po))) {
		po->redrawType = 0;
		return;
	}

	//Portal is zero-width: Only need to draw the separator.
	if (po->width == 0) {
		//draw the vertical separator right of this portal
		drawVerticalSeparator(po, 0);
		po->redrawType = 0;
		return;
	}

	searchInitHilite(po, &screenSearchP);

	//Make sure skipcol is valid, it depends on various options and the portal width.
	if (po->skipCol > 0 && (int)po->width > normalPortalColumnOffset(po)) {
		int w = 0;
		int width1 = po->width - normalPortalColumnOffset(po);
		int add = width1;

		while (w < po->skipCol) {
			if (w > 0)
				add = width1;
			w += add;
		}

		if (w != po->skipCol) {
			//always round down, the higher value may not be valid
			po->skipCol = w - add;
		}
	}

	int i = COL_PROLOGUE_WIDTH;
	//Set modTop to the first line that needs displaying because of
	//changes. Set modBot to the first line after the changes.
	LineNr modTop = po->redrawTop;
	LineNr modBot =  (po->redrawBott != 0) ? po->redrawBott + 1 : 0;
	if (book->needsRedraw) {
		if (modTop == 0 || modTop > book->needsRedrawTop) {
			modTop = book->needsRedrawTop;
			//Need to redraw lines above the change that may be included in a pattern match.
		}
		if (modBot == 0 || modBot < book->needsRedrawBott)
			modBot = book->needsRedrawBott;

		//When @hlsearch is on and using a multi-line search pattern, a change in one line may
		//make the Search hiliting in a previous line invalid. Simple solution: redraw all
		//visible lines above the change. Same for a match pattern.
		if (screenSearchP.rm.regprog && re_multiline(screenSearchP.rm.regprog))
			top_to_mod = true;
		else {
			MatchItem* cur = po->firstMatch;
			while (cur) {
				if (cur->match.regprog && re_multiline(cur->match.regprog)) {
					top_to_mod = true;
					break;
				}
				cur = cur->next;
			}
		}
	}

	if (searchLastLnumG > 0) {
		//CurSearch was used last time, need to redraw the line with it to
		//avoid having two matches hilited with CurSearch.
		if (modTop == 0 || modTop > searchLastLnumG)
			modTop = searchLastLnumG;
		if (modBot == 0 || modBot < searchLastLnumG + 1)
			modBot = searchLastLnumG + 1;
	}

	if (modTop != 0 && hasAnyFolding(po)) {
		//A change in a line can cause lines above it to become folded or unfolded. Find the
		//topmost book line that may be affected. If the line was previously folded and displayed,
		//get the first line of that fold. If the line is folded now, get the first folded line.
		//Use the minimum of these two.

		//Find last valid lines[] entry above modTop. Set lnumt to the line below it. If there
		//is no valid entry, use topLine. Find the first valid lines[] entry below modBot. Set
		//lnumb to this line. If there is no valid entry, use MAXLNUM.
		LineNr lnumt = po->topLine;
		LineNr lnumb = MAXLNUM;
		for (i = 0; i < po->validLines; ++i) {
			if (!po->lines[i].isValid) {
				continue;
			}
			if (po->lines[i].lastBookLnum < modTop)
				lnumt = po->lines[i].lastBookLnum + 1;
			if (lnumb == MAXLNUM && po->lines[i].bookLnum >= modBot) {
				lnumb = po->lines[i].bookLnum;
			}
		}

		(void)getFoldsPortal(po, modTop, OUT &modTop, NULL, true, NULL);
		if (modTop > lnumt)
			modTop = lnumt;

		//Now do the same for the bottom line (one above modBot).
		--modBot;
		(void)getFoldsPortal(po, modBot, NULL, OUT &modBot, true, NULL);
		++modBot;
		if (modBot < lnumb)
			modBot = lnumb;
	}

	//When a change starts above topLine and the end is below
	//topLine, start redrawing at topLine. If the end of the change is above topLine: do like
	//no change was made, but redraw the first line to find changes in syntax.
	if (modTop != 0 && modTop < po->topLine && modBot > po->topLine)
		modTop = po->topLine;
	po->redrawTop = 0;   //reset for next time
	po->redrawBott = 0;
	searchLastLnumG = 0;

	//When only displaying the lines at the top, set topEnd. Used when
	//portal has scrolled down for msg_scrolled.
	if (type == UPD_REDRAW_TOP) {
		j = 0;
		for (i = 0; i < po->validLines; ++i) {
			j += po->lines[i].height;
			if (j >= po->rowsToUpdate) {
				topEnd = j;
				break;
			}
		}
		if (topEnd == 0)
			//not found (cannot happen?): redraw everything
			type = UPD_NOT_VALID;
		else
			//top area defined, the rest is UPD_VALID
			type = UPD_VALID;
	}

	//Trick: we want to avoid clearing the screen twice. screenclear() will
	//set "isScreenClearedP" to true.  The special value MAYBE (which is still
	//non-zero and thus not false) will indicate that screenclear() was not called.
	if (isScreenClearedP)
		isScreenClearedP = MAYBE;

	//If there are no changes on the screen that require a complete redraw, handle three cases:
	//1: we are off the top of the screen by a few lines: scroll down
	//2: po->topLine is below po->lines[0].bookLnum: may scroll up
	//3: po->topLine is po->lines[0].bookLnum: find first entry in lines[] that needs updating.
	if ((type == UPD_VALID || type == UPD_SOME_VALID
				|| type == UPD_INVERTED || type == UPD_INVERTED_ALL)
		&& !po->bottFill && !po->bottFillOld
	) {
		if (modTop != 0
			&& po->topLine == modTop
			&& (!po->lines[0].isValid
				|| po->topLine == po->lines[0].bookLnum)
		) {
			//topLine is the first changed line and portal is not scrolled,
			//the scrolling from changed lines will be done further down.
		} ei (po->lines[0].isValid
			&& (po->topLine < po->lines[0].bookLnum
				|| (po->topLine == po->lines[0].bookLnum && po->topFill > po->topFillOld)
				)
		) {
			//New topline is above old topline: May scroll down.
			if (hasAnyFolding(po)) {
				//count the number of lines we are off, counting a sequence of folded lines as one
				j = 0;
				for (LineNr ln = po->topLine; ln < po->lines[0].bookLnum; ++ln) {
					++j;
					if (j >= po->height - 2)
						break;
					(void)getFoldsPortal(po, ln, NULL, OUT &ln, true, NULL);
				}
			} else
				j = po->lines[0].bookLnum - po->topLine;
			if (j < po->height - 2) {     //not too far off
				i = plines_m_win(po, po->topLine, po->lines[0].bookLnum - 1, po->height);
				//insert extra lines for previously invisible filler lines
				if (po->lines[0].bookLnum != po->topLine)
					i += diff_check_fill(po, po->lines[0].bookLnum) - po->topFillOld;
				if (i < (int)po->height - 2) {  //less than a screen off
					//Try to insert the correct number of lines.
					//If not the last portal, delete the lines at the bottom.
					//insertLinesIntoPortal may fail when the terminal can't do it.
					if (i > 0)
						drawCheckShouldBeDelay(false);
					if (insertLinesIntoPortal(po, 0, i, false, po == firstPor) == OK) {
						if (po->validLines != 0) {
						  //Need to update rows that are new, stop at first one that scrolled down
						  topEnd = i;
						  scrolled_down = true;

						  //Move the entries that were scrolled, disable
						  //the entries for the lines to be redrawn.
						  if ((po->validLines += j) > (int)po->height)
						     po->validLines = po->height;
						  for (idx = po->validLines; idx - j >= 0; idx--)
						     po->lines[idx] = po->lines[idx - j];
						  while (idx >= 0)
						     po->lines[idx--].isValid = false;
						}
					} else
						midStart = 0; //redraw all lines
				} else
					midStart = 0;    //redraw all lines
			} else
				midStart = 0;       //redraw all lines
		} else {
			//New topline is at or below old topline: May scroll up.
			//When topline didn't change, find first entry in lines[] that needs updating.

			//Try to find po->topLine in po->lines[].bookLnum.  The check
			//for "visibleRowsG" is in case "height" is incorrect somehow.
			j = -1;
			row = 0;
			for (i = 0; i < po->validLines && i < visibleRowsG; i++) {
				if (po->lines[i].isValid && po->lines[i].bookLnum == po->topLine) {
					j = i;
					break;
				}
				row += po->lines[i].height;
			}
			if (j == -1) {
				//if po->topLine is not in po->lines[].bookLnum redraw all lines
				midStart = 0;
			} else {
				//Try to delete the correct number of lines.
				//po->topLine is at po->lines[i].bookLnum.
				//If the topline didn't change, delete old filler lines,
				//otherwise delete filler lines of the new topline...
				if (po->lines[0].bookLnum == po->topLine)
					row += po->topFillOld;
				else
					row += diff_check_fill(po, po->topLine);
				//... but don't delete new filler lines.
				row -= po->topFill;
				if (row > visibleRowsG)  //just in case
					row = visibleRowsG;
				if (row > 0) {
					drawCheckShouldBeDelay(false);
					if (deleteLinesFromPortal(po, 0, row, false, po == firstPor, 0) == OK)
						bot_start = po->height - row;
					else
						midStart = 0;      //redraw all lines
				}
				if ((row == 0 || bot_start < 999) && po->validLines != 0) {
					//Skip the lines (below the deleted lines) that are still valid and don't need
					//redrawing. Copy their info upwards, to compensate for the deleted lines. Set
					//bot_start to the first row that needs redrawing.
					bot_start = 0;
					idx = 0;
					for (;;) {
						po->lines[idx] = po->lines[j];
						//stop at line that didn't fit, unless it is still valid (no lines deleted)
						if (row > 0 && bot_start + row + (int)po->lines[j].height > (int)po->height) {
						  po->validLines = idx + 1;
						  break;
						}
						bot_start += po->lines[idx++].height;

						//stop at the last valid entry in lines[].height
						if (++j >= po->validLines) {
						   po->validLines = idx;
						   break;
						}
					}
					//Correct the first entry for filler lines at the top
					//when it won't get updated below.
					if (po->o.diff && bot_start > 0) {
						int n = plines_win_nofill(po, po->topLine, false)
						     + po->topFill - adjust_plines_for_skipcol(po);
						if (n > (int)po->height)
						  n = po->height;
						po->lines[0].height = n;
					}
				}
			}
		}

		//When starting redraw in the first line, redraw all lines.
		if (midStart == 0)
			midEnd = po->height;

		//When deleteLinesFromPortal() or insertLinesIntoPortal() caused the screen to be
		//cleared (only happens for the first portal) or when screenclear()
		//was called directly above, "mustRedrawG" will have been set to
		//UPD_NOT_VALID, need to reset it here to avoid redrawing twice.
		if (isScreenClearedP == true)
			mustRedrawG = 0;
	} else {
		//Not UPD_VALID or UPD_INVERTED: redraw all lines.
		midStart = 0;
		midEnd = po->height;
	}

	if (type == UPD_SOME_VALID) {
		//UPD_SOME_VALID: redraw all lines.
		midStart = 0;
		midEnd = po->height;
		type = UPD_NOT_VALID;
	}

	//check if we are updating or removing the inverted part
	if ((visIsActiveG && book == curPor->book)
		|| (po->prevVisualEnd != 0 && type != UPD_NOT_VALID)
	) {
		LineNr from, to;

		if (visIsActiveG) {
			if (visModeG != po->prevVisualMode || type == UPD_INVERTED_ALL) {
				//If the type of Visual selection changed, redraw the whole
				//selection. Also when the ownership of the X selection is gained or lost.
				if (curPor->cursor.lnum < visStartG.lnum) {
					from = curPor->cursor.lnum;
					to = visStartG.lnum;
				} else {
					from = visStartG.lnum;
					to = curPor->cursor.lnum;
				}
				//redraw more when the cursor moved as well
				if (po->prevVisualEnd < from)
					from = po->prevVisualEnd;
				if (po->prevVisualEnd > to)
					to = po->prevVisualEnd;
				if (po->oldVisualLnum < from)
					from = po->oldVisualLnum;
				if (po->oldVisualLnum > to)
					to = po->oldVisualLnum;
			} else {
				//Find the line numbers that need to be updated: The lines between the old cursor
				//position and its current position. Also check if the Visual position changed.
				if (curPor->cursor.lnum < po->prevVisualEnd) {
					from = curPor->cursor.lnum;
					to = po->prevVisualEnd;
				} else {
					from = po->prevVisualEnd;
					to = curPor->cursor.lnum;
					if (from == 0)   //Visual mode just started
						from = to;
				}

				if (visStartG.lnum != po->oldVisualLnum || visStartG.col != po->oldVisualCol) {
					if (po->oldVisualLnum < from && po->oldVisualLnum != 0)
						from = po->oldVisualLnum;
					if (po->oldVisualLnum > to)
						to = po->oldVisualLnum;
					if (visStartG.lnum < from)
						from = visStartG.lnum;
					if (visStartG.lnum > to)
						to = visStartG.lnum;
				}
			}

			//If in block mode and changed column or curPor->cursWant: update all lines.
			//First compute the actual start and end column.
			if (visModeG == Ctrl_V) {
				ColNr fromc, toc;
				bookGetLeftRightVcols(po, &visStartG, &curPor->cursor, OUT &fromc, OUT &toc);
				++toc;
				if (curPor->cursWant == MAXCOL) {
					int cursor_above = curPor->cursor.lnum < visStartG.lnum;

					//Need to find the longest line.
					toc = 0;
					Pos pos;
					pos.coladd = 0;
					for (pos.lnum = curPor->cursor.lnum;
						 cursor_above ? pos.lnum <= visStartG.lnum : pos.lnum >= visStartG.lnum;
						 pos.lnum += cursor_above ? 1 : -1
					) {
						pos.col = (int)memGetBookLen(po->book, pos.lnum);
						ColNr t;
						bookGetVirtualColInVirtualMode(po, &pos, NULL, NULL, &t);
						if (toc < t)
						  toc = t;
					}
					++toc;
				}

				if (fromc != po->oldCursorFcol || toc != po->oldCursorLcol) {
					if (from > visStartG.lnum)
						from = visStartG.lnum;
					if (to < visStartG.lnum)
						to = visStartG.lnum;
				}
				po->oldCursorFcol = fromc;
				po->oldCursorLcol = toc;
			}
		} else { //not visual mode
			//Use the line numbers of the old Visual area.
			if (po->prevVisualEnd < po->oldVisualLnum) {
				from = po->prevVisualEnd;
				to = po->oldVisualLnum;
			} else {
				from = po->oldVisualLnum;
				to = po->prevVisualEnd;
			}
		}

		//There is no need to update lines above the top of the portal.
		if (from < po->topLine)
			from = po->topLine;

		//If we know the value of bottomLine, use it to restrict the update to
		//the lines that are visible in the portal.
		if (po->cacheState & VALID_BOTLINE) {
			if (from >= po->bottomLine)
				from = po->bottomLine - 1;
			if (to >= po->bottomLine)
				to = po->bottomLine - 1;
		}

		//Find the minimal part to be updated. Watch out for scrolling that made entries in lines[]
		//invalid. E.g., CTRL-U makes the first half of lines[] invalid and sets topEnd; need to
		//redraw from topEnd to the "to" line. A middle mouse click with a Visual selection may
		//change the text above the Visual area and reset isValid, do count these for midEnd (in srow)
		if (midStart > 0) {
			lnum = po->topLine;
			idx = 0;
			int srow = 0;    //starting screen row of the current text line
			if (scrolled_down)
				midStart = topEnd;
			else
				midStart = 0;
			while (lnum < from && idx < po->validLines) {  //find start
				if (po->lines[idx].isValid)
					midStart += po->lines[idx].height;
				ei (!scrolled_down)
					srow += po->lines[idx].height;
				++idx;
				if (idx < po->validLines && po->lines[idx].isValid)
					lnum = po->lines[idx].bookLnum;
				else
					++lnum;
			}
			srow += midStart;
			midEnd = po->height;
			for ( ; idx < po->validLines; ++idx) {     //find end
				if (po->lines[idx].isValid && po->lines[idx].bookLnum >= to + 1) {
					//Only update until first row of this line
					midEnd = srow;
					break;
				}
				srow += po->lines[idx].height;
			}
		}
	}

	if (visIsActiveG && book == curPor->book) {
		po->prevVisualMode = visModeG;
		po->prevVisualEnd = curPor->cursor.lnum;
		po->oldVisualLnum = visStartG.lnum;
		po->oldVisualCol = visStartG.col;
		po->oldCursWant = curPor->cursWant;
	} else {
		po->prevVisualMode = 0;
		po->prevVisualEnd = 0;
		po->oldVisualLnum = 0;
		po->oldVisualCol = 0;
	}

	//reset gotInterruptG, otherwise regexp won't work
	int save_gotInterrupt = gotInterruptG;
	gotInterruptG = 0;
	portFoldS.fi_level = 0;
	drawPortal(
			po,
			(UpdatePortalInfo){
				topEnd, midStart, midEnd, bot_start, modTop, modBot, oldBottLine, eof, top_to_mod
			}
	);

	//restore gotInterruptG, unless CTRL-C was hit while redrawing
	if (!gotInterruptG)
		gotInterruptG = save_gotInterrupt;
}

//Invoked after an asynchronous callback is called. If an echo command was used the cursor needs
//to be put back where it belongs. If hiliting was changed a redraw is needed. If
//"call_drawUpdateScreen" is false don't call drawUpdateScreen() when at the command line. If
//"redraw_message" is true.
pub void
redraw_after_callback(Boole call_drawUpdateScreen, Boole do_message) {
	++redrawingForCallbackP;

	if (   stateG == MODE_HITRETURN || stateG == MODE_ASKMORE
		|| stateG == MODE_SETWSIZE  || stateG == MODE_EXTERNCMD
		|| stateG == MODE_CONFIRM
	) {
		if (do_message)
			repeat_message();
	} ei (stateG & MODE_COMMLINE) {
		if (pum_visible())
			cmdline_pum_display();

		//Don't redraw when in prompt_for_number().
		if (commlineRowG > 0) {
			//Redrawing only works when the screen didn't scroll. Don't clear wildmenu entries.
			if (msg_scrolled == 0 && wild_menu_showing == 0 && call_drawUpdateScreen)
				drawUpdateScreen(0);

			//Redraw in the same position, so that the user can continue editing the command.
			redrawCommlineEx(false);
		}
	} ei ((stateG & (MODE_NORMAL | MODE_INSERT | MODE_TERMINAL)) != 0) {
		whUpdateTopline();
		whValidateCursor();

		//keep the command line if possible
		drawUpdateScreen(UPD_VALID_NO_UPDATE);
		setcursor();

		if (msg_scrolled == 0) {
			//don't want a hit-enter prompt when something else is displayed
			msg_didany = false;
			need_wait_return = false;
		}
	}
	cursor_on();
	uiOutFlush();

	--redrawingForCallbackP;
}

//Redraw the current portal later, with drawUpdateScreen(type).
//Set mustRedrawG only if not already set to a higher value.
//E.g. if mustRedrawG is UPD_CLEAR, type UPD_NOT_VALID will do nothing.
pub void
redraw_later(int type) {
	redrawPortLater(curPor, type);
}

pub void
redrawPortLater(Portal* po, Unt type) {
	if (!isExitingG && !redraw_not_allowed && po->redrawType < type) {
		po->redrawType = type;
		if (type >= UPD_NOT_VALID)
			po->validLines = 0;
		if (mustRedrawG < type)   //mustRedrawG is the maximum of all portals
			mustRedrawG = type;
	}
}

//Force a complete redraw later.  Also resets the hiliting.  To be used
//after executing a shell command that messes up the screen.
pub void
redraw_later_clear(void) {
	redraw_all_later(UPD_CLEAR);
	resetActiveDeco();
}

//Mark all portals to be redrawn later.  Except popup portals.
pub void
redraw_all_later(Unt type) {
	Portal* po;
	FOR_ALL_PORTALS(po)
		redrawPortLater(po, type);
	//This may be needed when switching tabs.
	drawSetMustRedraw(type);
}

#if 0  //not actually used yet, it probably should
//Mark all portals, including popup portals, to be redrawn.
pub void
redraw_all_portals_later(int type) {
	redraw_all_later(type);
	popup_redraw_all();      //redraw all popup portals
}
#endif

//Set "mustRedrawG" to "type" unless it already has a higher value or it is currently not allowed.
pub void
drawSetMustRedraw(Unt type) {
	if (!redraw_not_allowed && mustRedrawG < type)
		mustRedrawG = type;
}

//Mark all portals that are editing the current buffer to be updated later.
pub void
drawCurBookLater(int type) {
	drawBookLater(curBook, type);
}

pub void
drawBookLater(Book* book, int type) {
	Portal* po;
	FOR_ALL_PORTALS(po) {
		if (po->book == book)
			redrawPortLater(po, type);
	}
	//terminal in popup portal is not in list of portals
	if (curPor->book == book)
		redrawPortLater(curPor, type);
}

pub void
drawBookLineLater(Book* book, LineNr lnum) {
	Portal* po;
	FOR_ALL_PORTALS(po) {
		if (po->book == book && lnum >= po->topLine && lnum < po->bottomLine)
			drawPortLineLater(po, lnum);
	}
}

pub void
drawBookAndStatusLater(Book* book, int type) {
	if (wild_menu_showing != 0)
		//Don't redraw while the command line completion is displayed, it would disappear.
		return;
	Portal* po;
	FOR_ALL_PORTALS(po) {
		if (po->book == book) {
			redrawPortLater(po, type);
			po->statusLineNeedsRedraw = true;
		}
	}
}

//mark all status lines for redraw; used after first :cd
pub void
status_redraw_all(void) {
	Portal* po;
	FOR_ALL_PORTALS(po) {
		po->statusLineNeedsRedraw = true;
		redraw_later(UPD_VALID);
	}
}

//mark all status lines of the current book for redraw
pub void
drawAllStatusLinesOfCurBookLater(void) {
	Portal* po;
	FOR_ALL_PORTALS(po) {
		if (po->book == curBook) {
			po->statusLineNeedsRedraw = true;
			redraw_later(UPD_VALID);
		}
	}
}

//Redraw all status lines that need to be redrawn.
pub void
redraw_statuslines(void) {
	Portal* po;
	FOR_ALL_PORTALS(po) {
		if (po->statusLineNeedsRedraw)
			redrawPortalStatusLine(po, false);
	}

	if (needRedrawTabpanelG)
		draw_tabpanel(uiGetIsTabpanelRight());
}

//Redraw all status lines at the bottom of frame "frp".
pub void
redrawAllStatusLinesInFrame(Frame *fr) {
	if (fr->layout == FR_LEAF)
		fr->port->statusLineNeedsRedraw = true;
	ei (fr->layout == FR_ROW) {
		FOR_ALL_FRAMES(fr, fr->child)
			redrawAllStatusLinesInFrame(fr);
	} else { //frp->layout == FR_COL
		fr = fr->child;
		while (fr->next)
			fr = fr->next;
		redrawAllStatusLinesInFrame(fr);
	}
}

//Changed something in the current portal, at book line "lnum", which requires that line and
//possibly other lines to be redrawn.
//Used when entering/leaving Insert mode with the cursor on a folded line. Used to remove the "$"
//from a change command.
//Note that when also inserting/deleting lines redrawTop and redrawBott
//may become invalid and the whole portal will have to be redrawn.
pub void
drawPortLineLater(Portal* po, LineNr lnum) {
	redrawPortRangeLater(po, lnum, lnum);
}

pub void
redrawPortRangeLater(Portal* po, LineNr first, LineNr last) {
	if (last >= po->topLine && first < po->bottomLine) {
		if (po->redrawTop == 0 || po->redrawTop > first)
			po->redrawTop = first;
		if (po->redrawBott == 0 || po->redrawBott < last)
			po->redrawBott = last;
		redrawPortLater(po, UPD_VALID);
	}
}

//}}}
//{{{draw line (mid-level code)

#define MB_FILLER_CHAR '<'  //character used when a double-width character doesn't fit.

private void
overlayDeco(OUT Decoration* baseDeco, DecoOvInternal overlayingDeco) {
	switch (overlayingDeco) {
	case OVERLAY_DECO_INVERT: baseDeco->flags |= DECO_INVERSE; return;
	case OVERLAY_DECO_UNDER: baseDeco->flags |= DECO_UNDERLINE; return;
	case OVERLAY_DECO_UNDERCURL: baseDeco->flags |= DECO_UNDERCURL; return;
	case OVERLAY_DECO_UNDERDASH: baseDeco->flags |= DECO_UNDERDASH; return;
	case OVERLAY_DECO_ALTERED_BG: baseDeco->flags |= DECO_ALTERED_BG; return;
	default: return;
	}
}

//states for items that are drawn in sequence:
#define DRAWING_START    0 //nothing done yet, must be zero
#define DRAWING_COMMLINE 1 //commline portal column
#define DRAWING_NR       2 //line number
#define DRAWING_SIGN     3 //column for signs
#define DRAWING_DIFF     4 //@diff
#define DRAWING_TEXT     5 //text in the line

//Return true if CursorLineSign hilite is to be used.
private int
useCursorLineHilite(Portal* po, LineNr lnum) {
	return po->o.cursorLine && lnum == po->cursor.lnum;
}

//Get information needed to display the sign in line "m->lnum" in portal "po".
//If "nrcol" is true, the sign is going to be displayed in the number column.
//Otherwise the sign is going to be displayed in the sign column.
private void
drawSignOrPad(Portal* po, DrawCtx* m) {
	//Draw two cells with the sign value or blank.
	m->extraChar = '|';
	m->finalChar = ZERO;
	if (useCursorLineHilite(po, m->lnumToDraw))
		m->charDeco = getFullDecoration(HILITE_CurrentSign);
	else
		m->charDeco = getFullDecoration(HILITE_SignColumn);
	m->extraBytes.len = 1;
	//TODO implement signs
}

//Draw the relative line number and, if present, the sign. Draw to m->extra
private void
drawLineNumber(OUT DrawCtx* m, Portal* po) {
	int lnum_row = m->l.portal.start + m->fillerLines + m->textPropAbove_count;

	//Draw the line number (empty space after wrapping).
	//When there are text properties above the line, put the line number below them.
	if (m->l.portalRow == lnum_row){
		Long num = labs((Long)visibleLineDistanceFromCursor(po, m->lnumToDraw));
		if (num > 99)
			num = 99; //should be unreachable - who has a monitor with over 99 text lines?
		Unt bTens = num/10;
		Unt bOnes = (num - 10*bTens);

		m->extra[0] = bTens > 0 ? '0' + bTens : ' ';
		m->extra[1] = '0' + bOnes;
		m->extra[2] = ZERO;

		m->extraBytes.c = m->extra;
		m->extraChar = ZERO;
		m->finalChar = ZERO;
	} else {
		//If the line takes more than 1 screen row, fill extra rows with blanks
		m->extraChar = ' ';
		m->finalChar = ZERO;
	}
	m->extraBytes.len = 2;
	m->charDeco = getFullDecoration(HILITE_LineNr);
	//When @cursor.line is set, hilite the line number of the current line differently.
	//When @cursorlineopt does not have "line" only hilite the line number itself.
	//TODO: Can we use CursorLine instead of CursorLineNr when CursorLineNr isn't set?
	if (po->o.cursorLine
			&& m->lnumToDraw == po->cursor.lnum
			&& (m->l.portalRow == lnum_row || (m->l.portalRow > lnum_row))
	)
		m->charDeco = getFullDecoration(HILITE_CurrentLineNr);
	if (m->lnumToDraw < po->cursor.lnum && getDecoFlags(HILITE_LineNrAbove) != 0)
		//Use LineNrAbove
		m->charDeco = getFullDecoration(HILITE_LineNrAbove);
	ei (m->lnumToDraw > po->cursor.lnum && getDecoFlags(HILITE_LineNrBelow) != 0)
		//Use LineNrBelow
		m->charDeco = getFullDecoration(HILITE_LineNrBelow);
	lo("line nr fg %d bg %d presense %d",
			m->charDeco.fg, m->charDeco.bg, m->charDeco.fieldPresence);
}

private void
showbreakAndFiller(Portal* po, DrawCtx* m) {
	if (m->fillerTodo > 0) {
		//Draw "deleted" diff line(s).
		if (bookChar2Cells(fillCharsG.diff) > 1) {
			m->extraChar = '-';
			m->finalChar = ZERO;
		} else {
			m->extraChar = fillCharsG.diff;
			m->finalChar = ZERO;
		}
		m->extraBytes.len = po->width - m->l.screenAfterWrapping.col;
		m->charDeco = getFullDecoration(HILITE_DiffDeleted);
	}
}

//Return the cell size of virtual text after truncation.
private int
textprop_size_after_trunc(Portal* po, int padding, OUT Text* extra) {
	int space = (int)po->width - normalPortalColumnOffset(po);
	int strsize = 0;

	//if the remaining size is too small and 'wrap' is set we wrap anyway and use the next line
	if (space < PROP_TEXT_MIN_CELLS)
		space += po->width;
	space -= padding;

	S p;
	for (p = extra->c; p[0] != ZERO; p += utfCharLen(p)) {
		int clen = bookPtr2Cells(p);

		if (strsize + clen > space)
			break;
		strsize += clen;
	}
	extra->len = (int)(p - extra->c);

	return strsize;
}

//Take care of padding, right-align and truncation of virtual text after a line. if
//"numDecoCells" is not NULL then "extraBytes" is adjusted for any
//padding, right-align and truncation. Otherwise only the size is computed. When "numDecoCells"
//is NULL returns the number of screen cells used. Otherwise returns true when drawing
//continues on the next line.
pub int
text_prop_position(
	Portal* po,
	TextProp* t,
	OUT Text* extraBytes, //virtual text
	OUT int* numDecoCells //decoration cells, NULL if not used
){
	Boole wrap = t->col < MAXCOL || (t->flags & TEXT_PROP_WRAP);
	int padding = t->col == MAXCOL && t->len > 1 ? t->len - 1 : 0;
	Unt n_used = extraBytes->len;
	S l = NULL;
	int strsize = eeglStrSize(extraBytes->c);
	int cells = wrap
		? strsize
		: textprop_size_after_trunc(po, padding, OUT extraBytes);

	int before = 0;   //spaces before the text
	//spaces after the text
	int after = po->width - cells - normalPortalColumnOffset(po) - padding;
	if (after < 0) {
		//text "above" has too much padding to fit
		padding += after;
		after = 0;
	}

	//add 1 for ZERO, 2 for when '…' is used
	if (numDecoCells)
		l = alloc(n_used + before + after + (padding > 0 ? padding : 0) + 3);
	if (!numDecoCells || l) {
		int off = 0;

		if (numDecoCells) {
			memset(l, ' ', before);
			off += before;
			if (padding > 0) {
				memset(l + off, ' ', padding);
				off += padding;
			}
			copySubstrToAllocation(l + off, (Text){extraBytes->c, n_used});
			off += n_used;
		} else {
			off = before + after + padding + n_used;
			cells += before + after + padding;
		}
		if (numDecoCells) {
			if (n_used < extraBytes->len) {
				S lp = l + off - 1;

				Byte buf[MB_MAXBYTES + 1];
				S cp = buf;

				//change the last character to '…', converted to the current 'encoding'
				STRCPY(buf, "…");

				lp -= mb_ptr2cells(cp) - 1;
				lp -= mb_head_off(l, lp);
				STRCPY(lp, cp);
				n_used = lp - l + 3 - before - padding;
				if (cp != buf)
					eeglFree(cp);
			} ei (after > 0) {
				memset(l + off, ' ', after);
				l[off + after] = ZERO;
			}

			extraBytes->c = l;
			extraBytes->len = n_used + before + after + padding;
			*numDecoCells = mb_charlen(extraBytes->c);
			*numDecoCells -= after;
		}
	}

	if (!numDecoCells)
		return cells;
	return false;
}

//Call flushLine() using values from "m". Also takes care of putting "<<<" on the first line
//for @smoothscroll. When "clear_end" is true, clear until the end of
//the screen line.
private void
smoothFlushScreenLine(Portal* po, DrawCtx* m, Boole clear_end) {
	if (m->l.portalRow == 0 && po->skipCol > 0) {
		int off = (int)(???);
		int skip = 0;

		//Do not overwrite the line number, change "123 text" to "123<<<xt"
		while (skip < (int)po->width && ISDIGIT(mP.glif[off])) {
			++off;
			++skip;
		}

		for (int i = 0; i < 3 && i + skip < (int)po->width; ++i) {
			mP.glif[off] = '<';
			mP.composed[off] = 0;
			mP.deco[off].flags = getFullDecoration(HILITE_None).flags;
			++off;
		}
	}

	flushLine(
		(PosNoVirt){m->l.screenAfterWrapping.lnum, po->windowCol}, m->l.screenAfterWrapping.col,
		clear_end ? po->width : -po->width,
		m->l.virtualCol - 1, m->flushFlags
	);
}

//Called when finished with the line: draw the screen line and handle any hiliting until the
//right of the portal.
private void
finalizeDrawingLineOnScreen(Portal* po, DrawCtx* m) {
	Long v = (m->l.portal.start == 0 ? po->skipCol : 0);
	int wcol = m->l.screenAfterWrapping.col;
	//check if line ends before left margin
	if (m->l.virtualCol < v + wcol - normalPortalColumnOffset(po))
		m->l.virtualCol = v + wcol - normalPortalColumnOffset(po);

	if (m->lineDeco.hiId != HILITE_NULL || m->portalDeco.flags != 0) {
		int rightmost_vcol = 0;

		while ((m->l.screenAfterWrapping.col < (int)po->width)) {
			mP.glif[m->l.t] = ' ';
			composedP[m->l.t] = 0;

			Decoration deco = (m->lineDeco.hiId != HILITE_NULL) ? m->portalDeco : m->lineDeco;
			mP.deco[m->l.t].flags = deco.flags;
			mP.column[m->l.t] = m->l.virtualCol;
			++m->l.t;
			++m->l.screenAfterWrapping.col;
			++m->l.virtualCol;

			if ((m->l.virtualCol - m->l.virtualOffset) > rightmost_vcol && m->lineDeco.flags == 0
					&& m->portalDeco.flags == 0
			)
				break;
		}
	}

	//Set increasing virtual columns in columnP[] to set correct curswant
	//(or "coladd" for 'virtualedit') when clicking after end of line.
	m->flushFlags |= SLF_INC_VCOL;
	smoothFlushScreenLine(po, m, true);
	m->flushFlags &= ~SLF_INC_VCOL;
	++m->l.portalRow;
	++m->l.screenAfterWrapping.lnum;
}

//Start a screen line at column zero.
//When "save_extra" is true, save and reset extraBytes, etc.
private void
drawLineOnScreen_start(OUT DrawCtx* m, Boole save_extra) {
	m->l.screenAfterWrapping.col = 0;
	m->l.t = (Unt)(???);
	m->needLinebreak = false;

	if (save_extra) {
		//reset the drawing state for the start of a wrapped line
		m->state = DRAWING_START;
		m->savedExtra = m->extraBytes;
		m->textPropHasExtraSaved = m->textPropHasExtra;
		m->needLinebreak = true;
		m->saved_charDeco = m->charDeco;

		//these are not used until restored in drawLineOnScreen_continue()
		m->extraBytes.len = 0;
	}
}

//Called when m->state is set to DRAWING_TEXT.
private void
drawLineOnScreen_continue(DrawCtx* m) {
	if (m->savedExtra.len > 0) {
		//Continue item from end of wrapped line.
		m->extraBytes = m->savedExtra;
		m->textPropHasExtra = m->textPropHasExtraSaved;
		m->charDeco = m->saved_charDeco;
	} else
		m->charDeco = m->portalDeco;
}

private void
applyCursorlineHilite(DrawCtx* m) {
	overlayDeco(OUT &m->lineDeco, OVERLAY_DECO_ALTERED_BG);
}


//Actual text of the line. Return false if need to break from the loop in drawLineLoop
private Boole
drawLineContent(
		DrawCtx* m, Portal* port, Subcontext* c, SubSubcontext* sc, Unt currSymb
) {
	//At end of the text line or just after the last character.
	if ((m->didLine || sc->didLineDeco == 1) && !m->eol_hl_off) {
		//flag to indicate whether prevcol equals startcol of search_hl or one of the matches
		int prevcol_hl_flag = get_prevcol_hl_flag(
			port, &screenSearchP, (Long)(m->ptr - m->line) - (currSymb == ZERO)
		);
		//Invert at least one char, used for Visual and empty line or hilite match at end of
		//line. If it's beyond the last char on the screen, just overwrite that one (tricky!)  Not
		//needed when a '$' was displayed for 'list'.
		if (listCharsG.eol == sc->listCharEndOfLine
			&& ((sc->areaDeco.hiId != HILITE_NULL && m->l.virtualCol == m->l.invert.start
						&& (visModeG != Ctrl_V
								|| c->lnum == visStartG.lnum
								|| c->lnum == curPor->cursor.lnum)
						&& currSymb == ZERO
				 )
				 //hilite @hlsearch match at end of line
				 || (prevcol_hl_flag
						&& !(port->o.cursorLine && c->lnum == port->cursor.lnum
							&& !(port == curPor && visIsActiveG))
						&& m->diffHiId == 0
						&& sc->didLineDeco <= 1
					 )
				)
		) {
			int n = 0;
			if (m->l.screenAfterWrapping.col >= (int)port->width)
				n = -1;
			if (n != 0) {
				//At the portal boundary, hilite the last character instead (better than nothing)
				m->l.t += n;
				m->l.screenAfterWrapping.col += n;
			} else {
				//Add a blank character to hilite.
				mP.glif[m->l.t] = ' ';
				composedP[m->l.t] = 0;
			}
			if (sc->areaDeco.hiId == HILITE_NULL) {
				//Use decos from the match with highest priority among 'search_hl' and the match list
				HiliteId charHiId;
				get_search_match_hl(port, &screenSearchP, (Long)(m->ptr - m->line), &charHiId);
				m->charDeco = getFullDecoration(charHiId);
			}
			mP.deco[m->l.t] = m->charDeco;
			mP.column[m->l.t] = m->l.virtualCol;
			++m->l.screenAfterWrapping.col;
			++m->l.t;
			++m->l.virtualCol;
			m->eol_hl_off = true;
		}
	}

	//At end of the text line.
	if (m->didLine) {
		finalizeDrawingLineOnScreen(port, m);

		//Update cursorLineHeight and isCursorLineFolded if the cursor line
		//was updated (saves a call to plines() later).
		if (c->inCurLine) {
			curPor->cursorLineRow = m->l.portal.start;
			curPor->cursorLineHeight = m->l.portalRow - m->l.portal.start;
			curPor->isCursorLineFolded = false;
			curPor->cacheState |= (VALID_CHEIGHT|VALID_CROW);
		}
		return false;
	}

	Decoration vcolDecoSaved = EMPTY_DECO;

	if (m->state == DRAWING_TEXT)
		sc->prevVirtualCol = m->l.virtualCol;

	//Store character to be displayed.
	if (m->state < DRAWING_TEXT || m->cellsToSkip <= 0) {
		//Store the character.
		mP.glif[m->l.t] = currSymb;
		if (sc->mb_utf8) {
			composedP[m->l.t] = sc->multiByte;
			if ((currSymb & 0xff) == 0)
				mP.glif[m->l.t] = 0x80;   //avoid storing zero
			for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
				composingP[MAX_COMBINED_SYMBOLS * m->l.t + i] = sc->characterCombiner[i];
				if (sc->characterCombiner[i] == 0)
					return false;
			}
		} else
			composedP[m->l.t] = 0;

		if (sc->multiDeco.hiId < HILITE_NULL) {
			mP.deco[m->l.t].flags = sc->multiDeco.flags;
			sc->multiDeco = EMPTY_DECO;
		} else
			mP.deco[m->l.t].flags = m->charDeco.flags;

		columnP[m->l.t] = (m->state > DRAWING_NR && m->fillerTodo <= 0) ? m->l.virtualCol : -1;

		if (mb_char2cells(sc->multiByte) > 1) {
			//Need to fill two screen columns.
			++m->l.t;
			++m->l.screenAfterWrapping.col;
			//UTF-8: Put a 0 in the second screen char.
			mP.glif[m->l.t] = 0;

			if (m->state > DRAWING_NR && m->fillerTodo <= 0)
				columnP[m->l.t] = ++m->l.virtualCol;
			else
				columnP[m->l.t] = -1;

			//When "m->l.invert.end" is halfway a character, set it to the end
			//of the character, otherwise hiliting won't stop.
			if (m->l.invert.end == m->l.virtualCol)
				++m->l.invert.end;

		}
		++m->l.t;
		++m->l.screenAfterWrapping.col;
	} else
		m->cellsToSkip--;

	if (m->state > DRAWING_NR && sc->skippedCells > 0) {
		m->l.virtualCol += sc->skippedCells;
		sc->skippedCells = 0;
	}

	//Only advance the "m->l.virtualCol" when after the relative line number column
	if (m->state > DRAWING_NR && m->fillerTodo <= 0)
		++m->l.virtualCol;

	if (vcolDecoSaved.hiId < HILITE_NULL)
		m->charDeco = vcolDecoSaved;

	//restore decorations after last @listchars char
	if (sc->numDecoCells > 0 && m->state == DRAWING_TEXT && --(sc->numDecoCells) == 0)
		m->charDeco = sc->g;

	//At end of screen line and there is more to come: Display the line
	//so far. If there is no more to display it is caught above.
	if ((m->l.screenAfterWrapping.col >= (int)port->width)
			&& (m->state != DRAWING_TEXT
				|| m->ptr[0] != ZERO
				|| m->fillerTodo > 0
				|| sc->textPropAbove
				|| m->textPropNext <= c->lastTextpropTextInd
				|| (port->o.list && listCharsG.eol != ZERO && sc->listCharEndOfLine != UNT)
				|| (m->extraBytes.len != 0 && (m->extraChar != ZERO || m->extraBytes.c[0] != ZERO)))
	){
		smoothFlushScreenLine(port, m, true);
		++m->l.portalRow;
		++m->l.screenAfterWrapping.lnum;

		//When the portal is too narrow, draw all "@" lines.
		if (m->state != DRAWING_TEXT && m->fillerTodo <= 0) {
			drawVoidAtPortalEnd(port, '@', ' ', true, m->l.portalRow, port->height, HILITE_None);
			drawVerticalSeparator(port, m->l.portalRow);
			m->l.portalRow = m->l.portal.end;
		}

		//When line got too Long for screen, break here.
		if (m->l.portalRow == m->l.portal.end) {
			++m->l.portalRow;
			return false;
		}

		if (screenCursRowG == m->l.screenAfterWrapping.lnum - 1
			&& m->fillerTodo <= 0
			&& !sc->textPropAbove
			&& port->width == visibleColsG
		) {
			//Remember that the line wraps, used for modeless copy.
			mP.wrap[m->l.screenAfterWrapping.lnum - 1] = true;

			//Special trick to make copy/paste of wrapped lines work with xterm/screen: write an
			//extra character beyond the end of the line. This will work with all terminal types
			//(regardless of the xn,am settings). Only do this if the cursor is on the current line
			//(something has been written in it). Don't do this for a portal not at the right
			//screen border. First make sure we are at the end of the screen line, then output the
			//same character again to let the terminal know about the wrap. If the terminal
			//doesn't auto-wrap, we overwrite the character.
			if (screenCursColG != (int)port->width) {
				charToScreen(
					mP.lineStart[m->l.screenAfterWrapping.lnum - 1] + (Unt)topframeG->width - 1,
					m->l.screenAfterWrapping.lnum - 1,
					(int)(topframeG->width - 1)
				);
			}

			out_char(
				mP.glif[mP.lineStart[m->l.screenAfterWrapping.lnum - 1] + (topframeG->width - 1)]
			);

			//force a redraw of the first char on the next line
			mP.deco[mP.lineStart[m->l.screenAfterWrapping.lnum]].hiId = 0;
			drawResetCursorPosition();   //don't know where cursor is now
		}

		drawLineOnScreen_start(m, true);

		--m->fillerTodo;
		//When the filler lines are actually below the last line of the
		//file, don't draw the line itself, break here.
		if (m->fillerTodo == 0 && port->bottFill)
			return false;
	}
	return true;
}

#define SPWORDLEN 150

private void
drawDiff(DrawCtx* m, Subcontext* c, Portal* port) {
	if (c->lineChanges->num_changes > 0
		&& m->changeIndex >= 0
		&& m->changeIndex < c->lineChanges->num_changes - 1
	) {
		if (m->ptr - m->line >=
				c->lineChanges->changes[m->changeIndex + 1].dc_start[c->lineChanges->bufidx]
		) {
			m->changeIndex++;
		}
	}
	int added = false;
	if (c->lineChanges->num_changes > 0 && m->changeIndex >= 0
			&& m->changeIndex < c->lineChanges->num_changes
	) {
		added = diff_change_parse(
			c->lineChanges,
			c->lineChanges->changes + m->changeIndex,
			c->changeStart, c->changeEnd
		);
	}
	//When there is extra text (e.g. virtual text) it gets the
	//diff hiliting for the line, but not for changed text.
	if (m->diffHiId == HILITE_None
			&& m->ptr - m->line >= *c->changeStart
			&& m->extraBytes.len == 0
	)
		m->diffHiId = added
			? HILITE_DiffAddedTextInChanged : HILITE_DiffChangedTextInChanged;
	if ((m->diffHiId == HILITE_DiffChangedTextInChanged
				|| m->diffHiId == HILITE_DiffAddedTextInChanged)
			&& ((m->ptr - m->line >= *c->changeEnd && m->extraBytes.len == 0)
					|| (m->extraBytes.len > 0 && m->textPropHasExtra))
	)
		m->diffHiId = HILITE_None;      //changed line
	m->lineDeco = getFullDecoration(m->diffHiId);
	if (port->o.cursorLine && c->lnum == port->cursor.lnum)
		applyCursorlineHilite(m);
}

private PropType*
drawTextProps(
	DrawCtx* m, Subcontext* c, OUT SubSubcontext* sc,
	Boole inLineBreak, PropType* textPropType,
	OUT Decoration* syntaxDeco, OUT Decoration* textPropDeco,
	OUT Decoration* textPropDeco_comb,
	Portal* port, OUT Unt* loopJump
) {
	int pi;
	int bcol = (int)(m->ptr - m->line);
	int text_prop_id = 0;   //active property ID

	int countActiveTextProps = 0;

	if (m->extraBytes.len > 0 && !inLineBreak)
		--bcol;  //still working on the previous char, e.g. Tab

	//Check if any active property ends.
	for (pi = 0; pi < countActiveTextProps; ++pi) {
		int tpi = c->textPropIndices[pi];
		TextProp* t = c->textProps + tpi;

		//An inline property ends when after the start column plus
		//length. An "above" property ends when used and extraBytes.len == 0
		if ((t->col != MAXCOL && bcol >= t->col - 1 + t->len)) {
			if (pi + 1 < countActiveTextProps)
				MEMMOVE(c->textPropIndices + pi,
					c->textPropIndices + pi + 1,
					sizeof(int) * (countActiveTextProps - (pi + 1))
				);
			--countActiveTextProps;
			--pi;
			//not exactly right but should work in most cases
			if (inLineBreak && syntaxDeco->hiId == textPropDeco_comb->hiId)
				*syntaxDeco = EMPTY_DECO;
		}
	}

	if (m->extraBytes.len > 0 && inLineBreak)
		//not on the next char yet, don't start another prop
		--bcol;
	//Add any text property that starts in this column.
	while (m->textPropNext < c->textPropCount) {
		int active;
		TextProp *t = c->textProps + m->textPropNext;
		if (t->col == MAXCOL) {
			if (bcol == 0)
				active = true;
			ei (*m->ptr != ZERO)
				break;
			else {
				active = true;
			}
		} else {
			if (bcol < t->col - 1)
				break;
			active = bcol <= t->col - 1 + t->len;
		}

		if (active) {
			c->textPropIndices[countActiveTextProps] = m->textPropNext;
			countActiveTextProps++;
		}
		m->textPropNext++;
	}

	PropType* retVal;
	if (m->extraBytes.len == 0
		|| (!m->textPropHasExtra
			&& !(textPropType && (sc->textPropFlags & PT_FLAG_OVERRIDE) != 0))
	){
		*textPropDeco = EMPTY_DECO;
		*textPropDeco_comb = EMPTY_DECO;
		sc->textPropFlags = 0;
		retVal = NULL;
		text_prop_id = 0;
		sc->resetOverlayDeco = false;
	}
	if (countActiveTextProps > 0 && m->extraBytes.len == 0) {
		int used_tpi = -1;
		Decoration usedDeco = EMPTY_DECO;

		sc->textPropAbove = false;

		//Sort the properties on priority and/or starting last.
		//Then combine the decorations, highest priority last.
		sort_text_props(port->book, c->textProps, c->textPropIndices, countActiveTextProps);

		for (pi = 0; pi < countActiveTextProps; ++pi) {
			int tpi = c->textPropIndices[pi];
			TextProp* t = c->textProps + tpi;
			PropType* pt = bookGetTextPropType( port->book, t->type);

			//Only use a text property that can be displayed. Skip "after" properties when
			//wrap is off and at the end of the portal.
			if (pt && (pt->hilite > 0 || t->id == UNT) && t->id != UNT){
				if (pt->hilite > 0)
					*textPropDeco = getFullDecoration(pt->hilite);
				retVal = pt;
				sc->textPropFlags = pt->flags;
				text_prop_id = t->id;
				used_tpi = tpi;
			}
		}
		if (text_prop_id < 0 && used_tpi >= 0
			&& -text_prop_id <= port->book->textPropText.len
		){
			TextProp* t = c->textProps + used_tpi;
			Byte* p = ((Byte **)port->book ->textPropText.c)[ -text_prop_id - 1];
			int bail_out = false;

			//reset the ID in the copy to avoid it being used again
			t->id = UNT;

			if (p) {
				//Insert virtual text before the current char, or add after the line end
				m->extraBytes = text(p);
				m->extraChar = ZERO;
				m->finalChar = ZERO;
				m->textPropHasExtra = true;
				m->start_extra_for_textprop = true;
				m->extraDeco = usedDeco;
				sc->numDecoCells = mb_charlen(p);
				*textPropDeco = EMPTY_DECO;
				*textPropDeco_comb = EMPTY_DECO;
				if (m->ptr[0] == ZERO)
					//don't combine char deco after EOL
					sc->textPropFlags &= ~PT_FLAG_COMBINE;
				if (port->width > 2) {

					//Take care of padding, right-align and truncation.
					//Shared with win_lbr_chartabsize(), must do exactly the same.
					int start_line = text_prop_position(
						port, t, OUT &(m->extraBytes),
						OUT &sc->numDecoCells
					);

					m->l.virtualOffset += eeglStrSize(m->extraBytes.c);

					if (start_line) {
						finalizeDrawingLineOnScreen(port, m);

						//When line got too Long for screen, break here.
						if (m->l.portalRow == m->l.portal.end) {
							m->l.portalRow++;
							*loopJump = 1;
							return retVal;
						}
						drawLineOnScreen_start(m, true);
						bail_out = true;
					}
				}
			}

			//If the text didn't reach until the first portal column, we need to skip cells.
			if (m->cellsToSkip > 0) {
				if (m->extraBytes.len > (Unt)m->cellsToSkip) {
					m->extraBytes.len -= m->cellsToSkip;
					m->extraBytes.c += m->cellsToSkip;
					sc->skippedCells += m->cellsToSkip;
					m->cellsToSkip = 0;
				} else {
					//the whole text is left of the portal, drop it and advance to the next one
					m->cellsToSkip -= m->extraBytes.len;
					sc->skippedCells += m->extraBytes.len;
					m->extraBytes.len = 0;
					bail_out = true;
				}
			}

			//If another text prop follows the condition below at the last portal column must know.
			//If this is an "above" text prop and @wrap is off, then we must wrap anyway
			sc->textPropAbove = true;

			if (bail_out) {
				//starting a new line for "below"
				*loopJump = 2;
				return retVal;
			}
		}
	}
	return retVal;
}

private Unt
getNextCharFromExtra(DrawCtx* m, OUT SubSubcontext* sc, Portal* port,
		Short searchDecoSaved, Decoration areaDecoSaved, OUT Boole* inLineBreak
) {
	Unt currSymb;
	if (m->extraChar != ZERO || (m->extraBytes.len == 1 && m->finalChar != ZERO)) {
		currSymb = (m->extraBytes.len == 1 && m->finalChar != ZERO)
			? m->finalChar : m->extraChar;
		sc->multiByte = currSymb;
		if (mb_char2len(currSymb) > 1) {
			sc->mb_utf8 = true;
			sc->characterCombiner[0] = 0;
			currSymb = 0xc0;
		} else
			sc->mb_utf8 = false;
	} else {
		currSymb = m->extraBytes.c[0];
		sc->multiByte = currSymb;
		//If the UTF-8 character is more than one byte: Decode it into "multiByte".
		Unt multibLength = utfCharLen(m->extraBytes.c);
		sc->mb_utf8 = false;
		if (multibLength > (Unt)m->extraBytes.len)
			multibLength = 1;
		ei (multibLength > 1) {
			sc->multiByte = utfc_ptr2char(m->extraBytes.c, sc->characterCombiner);
			sc->mb_utf8 = false;
			currSymb = 0xc0;
		}
		if (multibLength == 0)  //at the ZERO at end-of-line
			multibLength = 1;

		//If a double-width char doesn't fit display a '>' in the last column
		if ((m->l.screenAfterWrapping.col >= (int)port->width - 1) && mb_char2cells(sc->multiByte) == 2) {
			currSymb = '>';
			sc->multiByte = '>';
			multibLength = 1;
			sc->mb_utf8 = false;
			sc->multiDeco = getFullDecoration(HILITE_None);
			if (m->cursorlineDeco.hiId != HILITE_NULL)
				overlayDeco(OUT &sc->multiDeco, OVERLAY_DECO_ALTERED_BG);

			//put the pointer back to output the double-width
			//character at the start of the next line.
			++m->extraBytes.len;
			m->extraBytes.c--;
		} else {
			m->extraBytes.len -= multibLength - 1;
			m->extraBytes.c += multibLength - 1;
		}
		m->extraBytes.c++;
	}
	m->extraBytes.len--;
	if (m->extraBytes.len == 0) {
		//Only restore searchHiId and areaDeco after "extraBytes.len" in
		//the next screen line is also done.
		if (m->savedExtra.len == 0) {
			if (m->searchHiId == HILITE_NULL)
				m->searchHiId = searchDecoSaved;
			if (sc->areaDeco.hiId == HILITE_NULL && *m->ptr != ZERO)
				sc->areaDeco = areaDecoSaved;

			if (m->textPropHasExtra)
				//m->extraDeco should be used at this position but not any further.
				sc->resetOverlayDeco = true;
		}

		m->textPropHasExtra = false;
		*inLineBreak = false;
	}
	return currSymb;
}

private Unt
getNextCharFromMain(DrawCtx* m, Subcontext* c, Portal* port, OUT SubSubcontext* sc,
		PropType* textPropType, Decoration textPropDeco
) {
	S prev_ptr = m->ptr;

	//Get a character from the line itself.
	Unt currSymb = *m->ptr;
	if (currSymb == ZERO) {
		//text is finished, may display a "below" virtual text
		m->didLine = true;
		//no more cells to skip
		m->cellsToSkip = 0;
	}

	sc->multiByte = currSymb;
	//If the UTF-8 character is more than one byte: Decode it into "multiByte".
	Unt multibLength = utfCharLen(m->ptr);
	sc->mb_utf8 = false;
	if (multibLength > 1) {
		sc->multiByte = utfc_ptr2char(m->ptr, sc->characterCombiner);
		//Overlong encoded ASCII or ASCII with composing char
		//is displayed normally, except a ZERO.
		if (sc->multiByte < 0x80) {
			currSymb = sc->multiByte;
		}
		sc->mb_utf8 = true;

		//At start of the line we can have a composing char.
		//Draw it as a space with a composing char.
		if (utf_iscomposing(sc->multiByte)) {
			for (int i = MAX_COMBINED_SYMBOLS - 1; i > 0; --i)
				sc->characterCombiner[i] = sc->characterCombiner[i - 1];
			sc->characterCombiner[0] = sc->multiByte;
			sc->multiByte = ' ';
		}
	}

	if ((multibLength == 1 && currSymb >= 0x80)
		|| (multibLength >= 1 && sc->multiByte == 0)
		|| (multibLength > 1 && (!isCharPrintable(sc->multiByte)))
	) {
		//Illegal UTF-8 byte: display as <xx>.
		//Non-BMP character : display as ? or fullwidth ?.
		transchar_hex(m->extra, sc->multiByte);
		m->extraBytes = text(m->extra);
		currSymb = m->extraBytes.c[0];
		sc->multiByte = strAdvanceMultibyte(&(m->extraBytes.c));
		sc->mb_utf8 = (currSymb >= 0x80);
		m->extraChar = ZERO;
		m->finalChar = ZERO;
		if (sc->areaDeco.hiId == HILITE_NULL && m->searchHiId == 0) {
			sc->numDecoCells = m->extraBytes.len + 1;
			m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
			sc->g = m->charDeco; //save current deco
		}
	} ei (multibLength == 0)  //at the ZERO at end-of-line
		multibLength = 1;

	//If a double-width char doesn't fit display a '>' in the
	//last column; the character is displayed at the start of the next line.
	if (( (m->l.screenAfterWrapping.col >= (int)port->width - 1)) && mb_char2cells(sc->multiByte) == 2) {
		currSymb = '>';
		sc->multiByte = currSymb;
		sc->mb_utf8 = false;
		multibLength = 1;
		sc->multiDeco = getFullDecoration(HILITE_None);
		//Put pointer back so that the character will be displayed at the start of next line
		m->ptr--;
	} ei (*m->ptr != ZERO)
		m->ptr += multibLength - 1;

	//If a double-width char doesn't fit at the left side display
	//a '<' in the first column. Don't do this for unprintable characters.
	if (m->cellsToSkip > 0 && multibLength > 1 && m->extraBytes.len == 0) {
		m->extraBytes.len = 1;
		m->extraChar = MB_FILLER_CHAR;
		m->finalChar = ZERO;
		currSymb = ' ';
		if (sc->areaDeco.hiId == HILITE_NULL && m->searchHiId == 0) {
			sc->numDecoCells = m->extraBytes.len + 1;
			m->extraDeco = getFullDecoration(HILITE_None);
		}
		sc->multiByte = currSymb;
		sc->mb_utf8 = false;
		multibLength = 1;
	}

	m->ptr++;

	if (c->hasExtraHiliting) {
		m->bufferLen = (Long)(m->ptr - m->line);
		if (port->o.list) {
			m->inMultispace = currSymb == ' '
				&& (*m->ptr == ' ' || (prev_ptr > m->line && prev_ptr[-1] == ' '));
			if (!m->inMultispace)
				m->multispacePos = 0;
		}

		//'list': Change char 160 to 'nbsp' and space to 'space' setting in @listchars.
		//But not when the character is followed by a composing character (use multibLength
		//to check that).
		if (port->o.list
			&& ((((currSymb == 160 && multibLength == 1)
					|| (sc->mb_utf8 && ((sc->multiByte == 160 && multibLength == 2)
							|| (sc->multiByte == 0x202f && multibLength == 3)))
				 )
				 && listCharsG.nbsp
				)
				)
		) {
			currSymb = (currSymb == ' ') ? ' ' : listCharsG.nbsp;
			if (sc->areaDeco.hiId == HILITE_NULL && m->searchHiId == 0) {
				sc->numDecoCells = 1;
				m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
			}
			sc->multiByte = currSymb;
			if (mb_char2len(currSymb) > 1) {
				sc->mb_utf8 = true;
				sc->characterCombiner[0] = 0;
				currSymb = 0xc0;
			} else
				sc->mb_utf8 = true;
		}

		if (currSymb == ' '
				&& ((c->trailcol != MAXCOL && m->ptr > m->line + c->trailcol)
						|| (c->leadcol != 0 && m->ptr < m->line + c->leadcol))
		){
			if (m->ptr > m->line + c->trailcol && listCharsG.trail)
				currSymb = listCharsG.trail;

			if (!sc->decoPriority) {
				sc->numDecoCells = 1;
				m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
			}
			sc->multiByte = currSymb;
			if (mb_char2len(currSymb) > 1) {
				sc->mb_utf8 = true;
				sc->characterCombiner[0] = 0;
				currSymb = 0xc0;
			} else
				sc->mb_utf8 = false;
		}
	}

	//Handling of non-printable characters.
	if (!isCharPrintable(currSymb)) {
		//when getting a character from the file, we may have to
		//turn it into something else on the way to putting it into "glif".
		if (currSymb == TAB && (!port->o.list || listCharsG.tab1)) {
			int tab_len = 0;
			Long vcol_adjusted = m->l.virtualCol; //removed showbreak len

			//tab amount depends on current column
			tab_len = (int)port->book->o.shiftWidth - vcol_adjusted
				% (int)port->book->o.shiftWidth - 1;

			m->extraBytes.len = tab_len;
			sc->mb_utf8 = false;   //don't draw as UTF-8
			if (port->o.list) {
				currSymb = (m->extraBytes.len == 0 && listCharsG.tab3)
								? listCharsG.tab3
								: listCharsG.tab1;
				m->extraChar = listCharsG.tab2;
				m->finalChar = listCharsG.tab3;
				sc->numDecoCells = tab_len + 1;
				m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
				sc->multiByte = currSymb;
				if (mb_char2len(currSymb) > 1) {
					sc->mb_utf8 = true;
					sc->characterCombiner[0] = 0;
					currSymb = 0xc0;
				}
			} else {
				m->finalChar = ZERO;
				m->extraChar = ' ';
				currSymb = ' ';
			}
		} ei (currSymb == ZERO
			&& m->extraBytes.len == 0
			&& (port->o.list
				|| ((m->l.invert.start >= 0 || c->invertColPrev >= 0)
						&& m->l.invert.end > m->l.virtualCol
						&& visModeG != Ctrl_V
						&& (m->l.screenAfterWrapping.col < (int)port->width)
						&& !(c->noInvertCursor
							&& c->lnum == port->cursor.lnum
							&& (ColNr)m->l.virtualCol == port->virtCol)
					)
				)
			&& sc->listCharEndOfLine != UNT
		){
			//Display a '$' after the line or hilite an extra character if the line break is
			//included. For a diff line the hiliting continues after the "$".
			if (m->diffHiId == 0 && m->lineDeco.hiId == HILITE_NULL) {
				//In virtualedit, visual selections may extend beyond end of line.
				if ((c->areaHiliting && virtual_active()
							&& m->l.invert.end != MAXCOL
							&& m->l.virtualCol < m->l.invert.end)
				) {
					m->extraBytes.len = 0;
				} else {
					m->extraBytes = tConst(u8"");
					m->extraChar = ZERO;
					m->finalChar = ZERO;
					m->extraBytes.len = 1;
				}
			}
			if (port->o.list && listCharsG.eol > 0)
				currSymb = listCharsG.eol;
			else
				currSymb = ' ';
			sc->listCharEndOfLine = UNT;
			m->ptr--;       //put it back at the ZERO
			if (!sc->decoPriority) {
				m->extraDeco = getFullDecoration(HILITE_None);
				sc->numDecoCells = 1;
			}
			sc->multiByte = currSymb;
			if (mb_char2len(currSymb) > 1) {
				sc->mb_utf8 = true;
				sc->characterCombiner[0] = 0;
				currSymb = 0xc0;
			} else
				sc->mb_utf8 = false;   //don't draw as UTF-8
		} ei (currSymb != ZERO) {
			m->extraBytes.c = transchar_buf(currSymb);
			if (m->extraBytes.len == 0)
				m->extraBytes.len = byte2cells(currSymb) - 1;
			m->extraChar = ZERO;
			m->finalChar = ZERO;
			m->extraBytes.len = byte2cells(currSymb) - 1;
			currSymb = m->extraBytes.c[0];
			m->extraBytes.c++;
			if (!sc->decoPriority) {
				sc->numDecoCells = m->extraBytes.len + 1;
				if (textPropType && (sc->textPropFlags & PT_FLAG_OVERRIDE) != 0)
					m->extraDeco = textPropDeco;
				else
					m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
			}
			sc->mb_utf8 = false;   //don't draw as UTF-8
		} ei (visIsActiveG
			&& (visModeG == Ctrl_V || visModeG == 'v')
			&& virtual_active()
			&& m->l.invert.end != MAXCOL
			&& m->l.virtualCol < m->l.invert.end
			&& ( (m->l.screenAfterWrapping.col < (int)port->width))
		){
			currSymb = ' ';
			m->ptr--;       //put it back at the ZERO
		} ei ((  m->diffHiId != HILITE_NULL
				|| m->portalDeco.hiId != HILITE_NULL
				|| m->lineDeco.hiId != HILITE_NULL
			) && (m->l.screenAfterWrapping.col < (int)port->width)
		){
			//Hilite until the right side of the portal
			currSymb = ' ';
			m->ptr--;       //put it back at the ZERO

			//Remember we do the char for line hiliting.
			sc->didLineDeco++;

			//don't do search HL for the rest of the line
			if (m->lineDeco.hiId != HILITE_NULL && m->charDeco.hiId == m->searchHiId
					&& (sc->didLineDeco > 1 || (port->o.list && listCharsG.eol > 0))
			)
				m->charDeco = m->lineDeco;
			//At end of line: if Sign is present with line hilite, reset charDeco
			//but not when cursorline is active
			if (c->signPresent && m->signHilites.lineHiId > 0 && m->state == DRAWING_TEXT
				&& !(port->o.cursorLine && c->lnum == port->cursor.lnum)
			)
				m->charDeco = getFullDecoration(m->signHilites.lineHiId);
			if (m->diffHiId == HILITE_DiffChangedTextInChanged
					|| m->diffHiId == HILITE_DiffAddedTextInChanged
			) {
				m->diffHiId = HILITE_None;
				if (c->visualDeco.hiId == HILITE_NULL || !decoEq(m->charDeco, c->visualDeco)) {
					m->charDeco = getFullDecoration(m->diffHiId);
					if (port->o.cursorLine && c->lnum == port->cursor.lnum)
						applyCursorlineHilite(m);
				}
			}
			if (m->portalDeco.hiId != HILITE_NULL) {
				m->charDeco = m->portalDeco;
				if (m->lineDeco.hiId != HILITE_NULL)
					m->charDeco = m->lineDeco;
			}
		}
	}
	return currSymb;
}

//Main loop for drawing real text to screen
private void
drawLineLoop(DrawCtx* m, Subcontext* c, Portal* port) {
	SubSubcontext sc;
	sc.multiByte = 0;      //decoded multi-byte character
	sc.textPropFlags = 0;
	sc.decoPriority = false;   //charDeco has priority
	sc.resetOverlayDeco = false;
	Unt characterCombiner[MAX_COMBINED_SYMBOLS];      //composing UTF-8 chars
	sc.characterCombiner = (Arr(Unt))characterCombiner;

	sc.listCharEndOfLine = listCharsG.eol; //eol until it's been used
	sc.areaDeco = EMPTY_DECO;      //decorations desired by hiliting
	Decoration areaDecoSaved;   //idem for areaDeco
	sc.prevVirtualCol = -1;      //"m.l.virtualCol" of previous character
	sc.skippedCells = 0;
	sc.textPropAbove = false;  //first doing virtual text above

	sc.mb_utf8 = false;   //screen char is UTF-8 char
	sc.multiDeco = EMPTY_DECO;   //decorations desired by multibyte

	Boole inLineBreak = false;   //extraBytes.len set for showing linebreak
	Decoration syntaxDeco = EMPTY_DECO; //decorations desired by syntax
	Decoration textPropDeco_comb = EMPTY_DECO;  //textPropDeco combined with syntaxDeco
	PropType* textPropType = NULL;
	Decoration textPropDeco = EMPTY_DECO;
	HiliteId searchDecoSaved = HILITE_NULL; //searchHiId to be used when extraBytes.len goes to
						                        //0
	m->didLine = false;  //set to true when line text done
	sc.numDecoCells = 0;
	sc.didLineDeco = 0;
	Boole onLastCol = false;
	int prevSyntaxCol = -1;   //column of prevCharDeco
	Decoration prevCharDeco = EMPTY_DECO; //syntaxDeco at prevSyntaxCol

	//Repeat for the whole displayed line.
	for (;;) {
		//Skip non-text states quickly when working on the text.
		if (m->state != DRAWING_TEXT) {
			if (m->state == DRAWING_START && m->extraBytes.len == 0) {
				m->state = DRAWING_COMMLINE;
				if (port == commPortPortG) {
					//Draw the commline character.
					m->extraBytes.len = 1;
					m->extraChar = commPortTypeG;
					m->finalChar = ZERO;
					m->charDeco = getFullDecoration(HILITE_None);
				}
			}
			if (m->state == DRAWING_COMMLINE && m->extraBytes.len == 0) {
				//Show the line number, if desired.
				m->state = DRAWING_NR;
				drawLineNumber(OUT m, port);
			}
			if (m->state == DRAWING_NR && m->extraBytes.len == 0) {
				//Show the sign column when desired.
				m->state = DRAWING_SIGN;
				drawSignOrPad(port, m);
			}

			//When only displaying the (relative) line number and that's done, stop here.
			if (c->drawingOnlyNumberCol > 0 && m->state == DRAWING_NR && m->extraBytes.len == 0) {
				smoothFlushScreenLine(port, m, false);
				//Need to update more screen lines if:
				//- LineNrAbove or LineNrBelow is used, or
				//- still drawing filler lines.
				if ((m->l.portalRow + 1 - m->l.portal.start < c->drawingOnlyNumberCol
						&& (   getFullDecoration(HILITE_LineNrAbove).flags != 0
							|| getFullDecoration(HILITE_LineNrBelow).flags != 0
							)
					)
					|| m->fillerTodo > 0
				) {
					++m->l.portalRow;
					++m->l.screenAfterWrapping.lnum;
					if (m->l.portalRow == m->l.portal.end)
						break;
					--m->fillerTodo;
					if (m->fillerTodo == 0 && port->bottFill)
						break;
					drawLineOnScreen_start(m, true);
					continue;
				} else
					break;
			}

			if (m->state == DRAWING_SIGN && m->extraBytes.len == 0) {
				m->state = DRAWING_DIFF;
				showbreakAndFiller(port, m);
			}

			if (m->state == DRAWING_DIFF && m->extraBytes.len == 0) {
				m->state = DRAWING_TEXT;
				drawLineOnScreen_continue(m);  //use m.saved_ values
			}
		}

		if (m->state == DRAWING_TEXT && (c->areaHiliting || c->hasExtraHiliting)) {
			if (c->textProps) {
				Unt loopJump = 0;
				textPropType = drawTextProps(
						m, c, &sc, inLineBreak, textPropType,
						OUT &syntaxDeco, OUT &textPropDeco, OUT &textPropDeco_comb, port,
						OUT &loopJump
				);
				if (loopJump == 1) {
					break;
				} ei (loopJump == 2) {
					continue;
				}
			}

			if (m->start_extra_for_textprop) {
				m->start_extra_for_textprop = false;
				//restore searchHiId and areaDeco when extraBytes.len is down to zero
				searchDecoSaved = m->searchHiId;
				areaDecoSaved = sc.areaDeco;
				m->searchHiId = 0;
				sc.areaDeco = EMPTY_DECO;
			}

			Decoration* areaDecoTmp = m->textPropHasExtra ? &areaDecoSaved : &sc.areaDeco;

			//handle Visual or match hiliting in this line
			if (m->l.virtualCol == m->l.invert.start
					|| (m->l.virtualCol + 1 == m->l.invert.start
						  && ((m->extraBytes.len == 0 && mb_ptr2cells(m->ptr) > 1)
									|| (m->extraBytes.len > 0 && mb_ptr2cells(m->extraBytes.c) > 1)
									)
						)
					|| ((int)sc.prevVirtualCol == c->invertColPrev
						  && sc.prevVirtualCol < m->l.virtualCol //not at margin
						  && m->l.virtualCol < m->l.invert.end)
			)
				*areaDecoTmp = c->visualDeco;      //start hiliting
			ei (areaDecoTmp->hiId != HILITE_NULL
				 && (m->l.virtualCol == m->l.invert.end
						|| (c->noInvertCursor && (ColNr)m->l.virtualCol == port->virtCol)
					)
			)
				areaDecoTmp->hiId = HILITE_NULL;      //stop hiliting

			if (m->extraBytes.len == 0) {
				//Check for start/end of 'hlsearch' and other matches. After end, check for
				//start/end of next match. When another match, have to check for start again.
				m->bufferLen = (Long)(m->ptr - m->line);
				m->searchHiId = update_search_hl(
					port, c->lnum, (ColNr)m->bufferLen, &(m->line), &screenSearchP, sc.didLineDeco,
					sc.listCharEndOfLine, OUT &onLastCol
				);
				m->ptr = m->line + (m->bufferLen);  //"line" may have been changed

				//Check if ComplMatchIns hilite is needed.
				if ((stateG & MODE_INSERT) && ins_compl_win_active(port)
						&& (c->inCurLine || ins_compl_lnum_in_range(c->lnum))
				){
					Decoration insMatchDeco = getDecorationIfColumnIsWithinCompletion(
						c->lnum, (int)(m->ptr - m->line)
					);
					if (insMatchDeco.hiId != HILITE_NULL) {
						m->searchHiId = insMatchDeco.hiId;
					}
				}
			}

			if (m->diffHiId != 0) {
				drawDiff(m, c, port);
			}

			if (c->hasExtraHiliting && m->extraBytes.len == 0) {
				syntaxDeco = EMPTY_DECO;
				//Get syntax decoration.
				if (m->syntaxHilitingOn) {
					//Get the syntax decoration for the character. If there is an error, disable
					//syntax hiliting
					*m->anyEmsgSave = anyEmsgG;
					anyEmsgG = false;

					m->bufferLen = (Long)(m->ptr - m->line);
					if (m->bufferLen == prevSyntaxCol)
						//at same column again
						syntaxDeco = prevCharDeco;
					else {
						syntaxDeco = prevCharDeco;
						prevSyntaxCol = m->bufferLen;
						prevCharDeco = syntaxDeco;
					}

					if (anyEmsgG) {
						m->syntaxHilitingOn = false;
						syntaxDeco = EMPTY_DECO;
					} else
						anyEmsgG = *m->anyEmsgSave;

					//Need to get the line again, a multi-line regexp may have made it invalid
					m->line = memGetLine(port->book, c->lnum, false);
					m->ptr = m->line + m->bufferLen;
				}
			}
			if (textPropType) {
				syntaxDeco = textPropDeco;
				textPropDeco_comb = syntaxDeco;
			}

			//Decide which of the hilite decorations to use.
			sc.decoPriority = true;
			if (sc.areaDeco.hiId != HILITE_NULL) {
				if (highlight_match)
					m->charDeco = sc.areaDeco;
				else
					//let search hilite show in Visual area if possible
					m->charDeco = getFullDecoration(m->searchHiId);
			} ei (m->searchHiId != 0) {
				m->charDeco = getFullDecoration(m->searchHiId);
			} ei (m->lineDeco.hiId != HILITE_NULL
				&& ((m->l.invert.start == -10 && m->l.invert.end == MAXCOL)
						|| m->l.virtualCol < m->l.invert.start
						|| sc.prevVirtualCol < c->invertColPrev
						|| m->l.virtualCol >= m->l.invert.end
					)
			){
				//Use m->lineDeco when not in the Visual or 'incsearch' area
				//(areaDeco may be empty when "noInvertCursor" is set).
				m->charDeco = m->lineDeco;
				sc.decoPriority = false;
			} else {
				m->charDeco = syntaxDeco;
				sc.decoPriority = false;
			}
			//override with text property hilite when "override" is true
			if (textPropType && (sc.textPropFlags & PT_FLAG_OVERRIDE) != 0)
				m->charDeco = textPropDeco;
		}

		//combine decoration with @portcolor
		if (m->portalDeco.hiId != HILITE_NULL && m->charDeco.hiId == HILITE_NULL)
			m->charDeco = m->portalDeco;

		//Get the next character to put on the screen. The "extraBytes" points to the extra stuff
		//that is inserted to represent special characters (non-printable stuff) and other things.
		//When all characters are the same, extraChar is used. If m->finalChar is set, it will
		//compulsorily be used at the end. "extraBytes" must end in a ZERO to avoid utfCharLen()
		//reads past "extraBytes[extraBytes.len]". For the '$' of the 'list' option,
		//extraBytes.len == 1, extraBytes == "".
		Unt currSymb = (m->extraBytes.len > 0)
			? getNextCharFromExtra(
					m, OUT &sc, port, searchDecoSaved, areaDecoSaved, OUT &inLineBreak
			 )
			: getNextCharFromMain(
					m, c, port, OUT &sc, textPropType, textPropDeco
			 );

		if (!drawLineContent(m, port, c, &sc, currSymb)) {
			break;
		}
	}  //for every character in the line
}

//{{{upper

//Render line "lnum" of portal "po" and send it to the screen. Start at row "startrow", stop at
//"endrow". When only updating the number column, "drawingOnlyNumberCol" is set to the height of
//the line, otherwise it is set to 0.
//
//Return the number of last screen row the line occupies.
private int
drawLineOnScreen(
	Portal* port,
	LineNr lnum,
	int startScreenRow,
	int endrow,
	int drawingOnlyNumberCol
){
	DrawCtx m;     //mutable context between the massive functions here
	Subcontext c;    //immutable context
	c.inCurLine = port == curPor && lnum == curPor->cursor.lnum;
	m.cellsToSkip = 0;    //nr of cells to skip for leftCol or skipCol
	c.invertColPrev = -2;   //start of inverting after cursor
	c.noInvertCursor = false;   //don't invert the cursor
	c.isLineVisible = false;
	Pos pos;

	c.areaHiliting = false; //Visual or incsearch hiliting in this line
	m.searchHiId = 0;   //decorations desired by 'hlsearch' or ComplMatchIns
	m.syntaxHilitingOn = false;   //this buffer has syntax hiliting
	c.lastTextpropTextInd = UNT;
	m.textPropNext = 0;   //next text property to use
	c.textProps = NULL;
	c.textPropIndices = NULL;
	c.visualDeco = EMPTY_DECO;      //decorations for Visual and incsearch hiliting
	c.lineDecoSaved = EMPTY_DECO;
	c.currCheckedCol = 0;   //checked column for current line
	c.hasExtraHiliting = false;   //has extra hiliting
	int changeStart = MAXCOL;   //first col of changed area
	int changeEnd = -1;   //last col of changed area
	m.changeIndex = -1;
	m.inMultispace = false;   //in multiple consecutive spaces
	m.multispacePos = 0;   //position in lcs-multispace string

	//margin columns for the screen line, needed for when @cursorlineopt contains "screenline"
	c.left_curline_col = 0;
	c.right_curline_col = 0;
	Subcontext sc = (Subcontext) {.trailcol = 0, .leadcol = 0};

	if (startScreenRow > endrow)      //past the end already!
		return startScreenRow;

	CLEAR_FIELD(m);

	m.lnumToDraw = lnum;
	m.l.portal.start = startScreenRow;
	m.l.portal.end = endrow;
	m.l.portalRow = startScreenRow;
	m.l.screenAfterWrapping.lnum = m.l.portalRow + port->windowRow;
	m.l.invert.start = -10;
	m.l.invert.end = MAXCOL;

	if (drawingOnlyNumberCol == 0) { //normal line, with content
		//handle Visual active in this portal
		if (visIsActiveG && port->book == curPor->book) {
			Pos* top;
			Pos* bot;
			if (LTOREQ_POS(curPor->cursor, visStartG)) {
				//Visual is after curPor->cursor
				top = &curPor->cursor;
				bot = &visStartG;
			} else {
				//Visual is before curPor->cursor
				top = &visStartG;
				bot = &curPor->cursor;
			}

			c.isLineVisible = (lnum >= top->lnum && lnum <= bot->lnum);
			if (visModeG == Ctrl_V) {
				//block mode
				if (c.isLineVisible) {
					m.l.invert.start = port->oldCursorFcol;
					m.l.invert.end = port->oldCursorLcol;
				}
			} else {
				//non-block mode
				if (lnum > top->lnum && lnum <= bot->lnum)
					m.l.invert.start = 0;
				ei (lnum == top->lnum) {
					if (visModeG == VIS_LINE)   //linewise
						m.l.invert.start = 0;
					else {
						bookGetVirtualColInVirtualMode(
							port, top, (ColNr *)&m.l.invert.start, NULL, NULL
						);
						if (gchar_pos(top) == ZERO)
							m.l.invert.end = m.l.invert.start + 1;
					}
				}
				if (visModeG != 'V' && lnum == bot->lnum) {
					if (bot->col == MAXCOL)
						m.l.invert.end = MAXCOL;
					else {
						pos = *bot;
						bookGetVirtualColInVirtualMode(port, &pos, NULL, NULL, (ColNr *)&m.l.invert.end);
						++m.l.invert.end;
					}
				}
			}

			//Check if the character under the cursor should not be inverted
			if (!highlight_match && c.inCurLine)
				c.noInvertCursor = true;

			//if inverting in this line set areaHiliting
			if (m.l.invert.start >= 0) {
				c.areaHiliting = true;
				c.visualDeco = getFullDecoration(HILITE_VisualMode);
			}
		}
		//handle @incsearch and ":s///c" hiliting
		ei (highlight_match
			&& port == curPor
			&& lnum >= curPor->cursor.lnum
			&& lnum <= curPor->cursor.lnum + search_match_lines
		){
			if (lnum == curPor->cursor.lnum)
				getvcol(curPor, &(curPor->cursor), (ColNr *)&m.l.invert.start, NULL, NULL);
			else
				m.l.invert.start = 0;
			if (lnum == curPor->cursor.lnum + search_match_lines) {
				pos.lnum = lnum;
				pos.col = search_match_endcol;
				getvcol(curPor, &pos, (ColNr *)&m.l.invert.end, NULL, NULL);
			} else
				m.l.invert.end = MAXCOL;
			//do at least one character; happens when past end of line
			if (m.l.invert.start == m.l.invert.end && search_match_endcol)
				m.l.invert.end = m.l.invert.start + 1;
			c.areaHiliting = true;
			overlayDeco(OUT &c.visualDeco, OVERLAY_DECO_INVERT);
		}
	}

	LineDiffStatus linestatus;
	m.fillerLines = diff_check_with_linestatus(port, lnum, OUT &linestatus);

	DiffLine lineChanges;
	CLEAR_FIELD(lineChanges);

	//Changed lines hilitin'
	if (linestatus != LINE_STATUS_UNCHANGED) {
		if (linestatus == LINE_STATUS_CHANGED) {
			if (diff_find_change(port, lnum, &lineChanges)) {
				m.diffHiId = HILITE_DiffTextAdd;   //added line
			} ei (lineChanges.num_changes > 0) {
				int added = diff_change_parse(
					&lineChanges, &lineChanges.changes[0], &changeStart, &changeEnd
				);
				if (changeStart == 0) {
					if (added)
						m.diffHiId = HILITE_DiffAddedTextInChanged;
					else
						m.diffHiId = HILITE_DiffChangedTextInChanged;
				} else
					m.diffHiId = HILITE_None; //unchanged text on changed line
				m.changeIndex = 0;
			} else {
				m.diffHiId = HILITE_None;   //changed line
				m.changeIndex = 0;
			}
		} else
			m.diffHiId = HILITE_DiffTextAdd;

		c.areaHiliting = true;
	}

	if (lnum == port->topLine)
		m.fillerLines = port->topFill;

	m.fillerTodo = m.fillerLines;

	c.signPresent = markGetSignDecorations(port, lnum, OUT &m.signHilites);

	//If this line has a sign with line hiliting, set m.lineDeco.
	if (c.signPresent) {
		m.lineDeco = getFullDecoration(m.signHilites.lineHiId);
		//Hilite the current line in the location portal
	}
	if (isLocationListBook(port->book) && llCurrentEntry(port) == lnum)
		m.lineDeco = getFullDecoration(HILITE_LocationPortalSelected);

	if (m.lineDeco.flags != 0)
		c.areaHiliting = true;

	m.line = memGetLine(port->book, lnum, false);
	m.ptr = m.line;

	if (port->o.list) {
		if (listCharsG.trail || listCharsG.nbsp)
			c.hasExtraHiliting = true;

		//find start of trailing whitespace
		if (listCharsG.trail) {
			c.trailcol = memGetBookLen(port->book, lnum);
			while (c.trailcol > (ColNr)0 && SPACE_OR_TAB(m.ptr[sc.trailcol - 1]))
				--c.trailcol;
			c.trailcol += (ColNr)(m.ptr - m.line);
		}
	}

	m.portalDeco = getFullDecoration(HILITE_None);
	if (m.portalDeco.flags != 0) {
		c.areaHiliting = true;
	}

	//When skipCol is non-zero and there is virtual text above the actual
	//text, then this much of the virtual text is skipped.
	int skippedVirtualLen = 0;

	if (PORTAL_IS_POPUP(port))
		m.flushFlags |= SLF_POPUP;

	S propStart;
	c.textPropCount = get_text_props(OUT &propStart, port->book, lnum, false);
	//Text properties
	if (c.textPropCount > 0) {
		//Make a copy of the properties, so that they are properly aligned.
		c.textProps = ALLOC_MULT(TextProp, sc.textPropCount);
		MEMMOVE(OUT c.textProps, propStart, sc.textPropCount * sizeof(TextProp));

		//Allocate an array for the indexes.
		c.textPropIndices = ALLOC_MULT(int, sc.textPropCount);
		c.areaHiliting = true;
		c.hasExtraHiliting = true;

		//Find the last text property that inserts text
		for (Unt i = 0; i < c.textPropCount; ++i) {
			if (c.textProps[i].id == UNT)
				c.lastTextpropTextInd = i;
		}

		//Text props are above and move the line number down to where the text
		//is. Only count the ones that are visible, not those that are skipped because of skipCol
		int text_width = port->width - normalPortalColumnOffset(port);
		for (Unt i = c.textPropCount - 1; i < c.textPropCount; --i) {
			if (lnum == port->topLine && port->skipCol - skippedVirtualLen >= text_width){
				//This virtual text above is skipped, remove it from the array
				skippedVirtualLen += text_width;
				for (Unt j = i + 1; j < c.textPropCount; ++j)
					c.textProps[j - 1] = sc.textProps[j];
				++i;
				c.textPropCount--;
			} else
				++m.textPropAbove_count;
		}
	}

	if (drawingOnlyNumberCol > 0) {
		//skip over rows only used for virtual text above
		m.l.portalRow += m.textPropAbove_count;
		if (m.l.portalRow >= m.l.portal.end) {
			eeglFree(c.textProps);
			eeglFree(c.textPropIndices);
			return m.l.portalRow;
		}
		m.l.screenAfterWrapping.lnum = m.textPropAbove_count;
	}

	c.vcolFirstChar = 0;

	//If a single line that doesn't fit: Advance to the first character to be displayed.
	m.bufferLen = startScreenRow == 0 ? port->skipCol - skippedVirtualLen : 0;
	if (m.bufferLen > 0 && drawingOnlyNumberCol == 0) {
		Byte* prev_ptr = m.ptr;
		CharTableSize cts;
		int charsize = 0;
		int head = 0;

		bookInitCharsForKeywordsSizeArg(OUT &cts, port, lnum, m.l.virtualCol, m.line, m.ptr);
		while (cts.cts_vcol < m.bufferLen && cts.cts_ptr[0] != ZERO) {
			head = 0;
			charsize = win_lbr_chartabsize(&cts);
			cts.cts_vcol += charsize;
			prev_ptr = cts.cts_ptr;
			MB_PTR_ADV(cts.cts_ptr);
			if (port->o.list) {
				m.inMultispace = *prev_ptr == ' '
					&& (*cts.cts_ptr == ' ' || (prev_ptr > m.line && prev_ptr[-1] == ' '));
				if (!m.inMultispace) {
					m.multispacePos = 0;
				}
			}
		}
		m.l.virtualCol = cts.cts_vcol;
		m.ptr = cts.cts_ptr;
		clear_chartabsize_arg(&cts);

		//When:
		//- 'cuc' is set, or
		//- the visual mode is active,
		//the end of the line may be before the start of the displayed part.
		if (m.l.virtualCol < m.bufferLen
				&& (virtual_active() || (visIsActiveG && port->book == curPor->book))
		)
			m.l.virtualCol = m.bufferLen;

		//Handle a character that's not completely on the screen: Put ptr at that character but skip
		//the first few screen characters.
		if (m.l.virtualCol > m.bufferLen) {
			m.l.virtualCol -= charsize;
			m.ptr = prev_ptr;
		}
		if (m.bufferLen > m.l.virtualCol)
			m.cellsToSkip = m.bufferLen - m.l.virtualCol - head;

		//Adjust for when the inverted text is before the screen,
		//and when the start of the inverted text is before the screen.
		if (m.l.invert.end <= m.l.virtualCol)
			m.l.invert.start = 0;
		ei (m.l.invert.start >= 0 && m.l.invert.start < m.l.virtualCol)
			m.l.invert.start = m.l.virtualCol;
	}

	//Correct hiliting for cursor that can't be disabled. Avoids having to check this for each
	//character
	if (m.l.invert.start >= 0) {
		if (c.noInvertCursor) {
			if ((ColNr)m.l.invert.start == port->virtCol) {
				//hiliting starts at cursor, let it start just after the cursor
				c.invertColPrev = m.l.invert.start;
				m.l.invert.start = -1;
			} ei ((ColNr)m.l.invert.start < port->virtCol)
				//restart hiliting after the cursor
				c.invertColPrev = port->virtCol;
		}
		if (m.l.invert.start >= m.l.invert.end)
			m.l.invert.start = -1;
	}

	if (drawingOnlyNumberCol == 0) {
		m.bufferLen = (Long)(m.ptr - m.line);
		c.areaHiliting = c.areaHiliting || searchPrepareHiliteLine(
			port, lnum, (ColNr)m.bufferLen, &m.line, &screenSearchP, OUT &m.searchHiId
		);
		m.ptr = m.line + m.bufferLen; //"line" may have been updated
	}

	if ((stateG & MODE_INSERT) != 0 && ins_compl_win_active(port)
				&& (c.inCurLine || ins_compl_lnum_in_range(lnum))
	)
		c.areaHiliting = true;

	//Cursor line hiliting for 'cursorline' in the current portal.
	if (port->o.cursorLine && lnum == port->cursor.lnum) {
		//Do not show the cursor line in the text when Visual mode is active,
		//because it's not clear what is selected then.
		if (!(port == curPor && visIsActiveG)) {
			applyCursorlineHilite(&m);
			c.areaHiliting = true;
		}
	}

	drawLineOnScreen_start(OUT &m, false);
	c.lnum = lnum,
	c.drawingOnlyNumberCol = drawingOnlyNumberCol;
	c.lineChanges = &lineChanges;
	c.changeStart = &changeStart;
	c.changeEnd = &changeEnd;

	drawLineLoop(&m, &sc, port);

	eeglFree(c.textProps);
	eeglFree(c.textPropIndices);
	return m.l.portalRow;
}

//}}}
//}}}
//{{{tabpanel

private void
drawTextLen_for_tabpanel(
	Unt tplmode,
	S p,
	Unt len,
	Decoration deco,
	Tabpanel* tapa,
	Boole isRight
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
					*tapa->pcol, tapa->col_end, deco, isRight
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
						*tapa->pcol, tapa->col_end, deco, isRight
					);
				*tapa->pcol = tapa->col_end;

				if (tapa->col_end < chcells)
					break;
			}

			if (*tapa->pcol + chcells <= tapa->col_end) {
				int off = isRight ? topframeG->width : 0;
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


//default tabpanel drawing behavior if @tabpanel is empty.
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
	Boole isRight = uiGetIsTabpanelRight();

	if (modified || countPortals > 1) {
		if (countPortals > 1) {
			eeSnprintf(nameBuffG, MAXPATHL, "%d", countPortals);
			len = (Unt)STRLEN(nameBuffG);
			drawTextLen_for_tabpanel(
					tplmode, nameBuffG, len, getFullDecoration(HILITE_OutputOfAutocmd), tapa,
					uiGetIsTabpanelRight()
			);
		}
		if (modified) {
			buf[0] = '+';
			drawTextLen_for_tabpanel(tplmode, buf, 1, defaultDeco, tapa, isRight);
		}

		buf[0] = TPL_FILLCHAR;
		drawTextLen_for_tabpanel(tplmode, buf, 1, defaultDeco, tapa, isRight);
	}

	drawGetTranslatedBookName(tapa->currPort->book);
	shorten_dir(nameBuffG);
	len = (int)STRLEN(nameBuffG);
	drawTextLen_for_tabpanel(
			tplmode, nameBuffG, len, getFullDecoration(0), tapa, uiGetIsTabpanelRight()
	);

	//fill the tailing area of current row.
	if (*tapa->prow >= tapa->offsetrow && *tapa->prow < tapa->offsetrow + tapa->maxrow) {
		fillRowsWithTwoCharsWithTailingArea(
			tplmode, *tapa->prow - tapa->offsetrow, *tapa->prow - tapa->offsetrow + 1,
			*tapa->pcol, tapa->col_end, defaultDeco, isRight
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
		p, STATLINE_TABPANEL, OPT_LOCAL,
		TPL_FILLCHAR, tapa->col_end - tapa->col_start
	);

	eeglFree(p);
	tapa->currPort->o.diff = diffSaved;

	Decoration currDeco = getFullDecoration(0);
	p = buf;
	drawTextLen_for_tabpanel(tplmode, p, (int)STRLEN(p), currDeco, tapa, uiGetIsTabpanelRight());

	//fill the tailing area of current row.
	if (*tapa->prow >= tapa->offsetrow && *tapa->prow < tapa->offsetrow + tapa->maxrow) {
		fillRowsWithTwoCharsWithTailingArea(
			tplmode, *tapa->prow - tapa->offsetrow, *tapa->prow + 1 - tapa->offsetrow,
			*tapa->pcol, tapa->col_end, currDeco, uiGetIsTabpanelRight()
		);
	}
	*tapa->pcol = tapa->col_end;
}

#define VERT_LEN    1

//draw the tabpanel.
pub void
draw_tabpanel(Boole isRight) {
	int saved_keyWasTypedG = keyWasTypedG;
	int saved_gotInterruptG = gotInterruptG;
	Unt maxwidth = tabpanel_width();
	char vsDecoFlags = getDecoFlags(HILITE_VertSplit);
	Unt curtab_row = 0;

	if (maxwidth == 0)
		return;

	//Reset gotInterruptG to avoid bookRenderStatusLine() isn't evaluted.
	gotInterruptG = false;

	if (isRight) {
		//draw main contents in tabpanel
		drawTabpanelPart(
			TPLMODE_GET_CURTAB_ROW, VERT_LEN, maxwidth - VERT_LEN, OUT &curtab_row, NULL
		);
		drawTabpanelPart(TPLMODE_REDRAW, VERT_LEN, maxwidth, OUT &curtab_row, NULL);
		//draw vert separator in tabpanel
		for (Unt vsrow = 0; vsrow < commlineRowG; vsrow++)
			screen_putchar(fillCharsG.tpl_vert, vsrow, topframeG->width, vsDecoFlags);
	} else {
		//draw main contents in tabpanel
		drawTabpanelPart(TPLMODE_GET_CURTAB_ROW, 0, maxwidth - VERT_LEN, OUT &curtab_row, NULL);
		drawTabpanelPart(TPLMODE_REDRAW, 0, maxwidth - VERT_LEN, OUT &curtab_row, NULL);
		//draw vert separator in tabpanel
		for (Unt vsrow = 0; vsrow < commlineRowG; vsrow++)
			screen_putchar(fillCharsG.tpl_vert, vsrow, maxwidth - VERT_LEN, vsDecoFlags);
	}

	gotInterruptG |= saved_gotInterruptG;

	//A user function may reset keyWasTypedG, restore it.
	keyWasTypedG = saved_keyWasTypedG;

	needRedrawTabpanelG = false;
}

//Fill tailing area between {start_row} and {end_row - 1}.
private void
fillRowsWithTwoCharsWithTailingArea(
	Unt tplmode,
	int row_start,
	int row_end,
	int col_start,
	int col_end,
	Decoration deco,
	Boole isRight
) {
	if (tplmode == TPLMODE_REDRAW)
		fillRowsWithTwoChars(
			row_start, row_end,
			(isRight ? topframeG->width : 0) + col_start,
			(isRight ? topframeG->width : 0) + col_end,
			TPL_FILLCHAR, TPL_FILLCHAR, deco
		);
}

//do something by tplmode for drawing tabpanel.
private void
drawTabpanelPart(
	Unt tplmode,
	Unt col_start,
	Unt col_end,
	OUT Unt* pcurtab_row,
	OUT Unt* tabNr
){
	Decoration fillerDeco = getFullDecoration(HILITE_TabpanelFill);
	Unt col = col_start;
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
	Boole isRight = uiGetIsTabpanelRight();

	Unt row;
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
						  col, tapa.col_end, getFullDecoration(0), isRight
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
		tplmode, row - tapa.offsetrow, tapa.maxrow, tapa.col_start, tapa.col_end, fillerDeco,
		isRight
	);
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
			optChangeStringOptionDirect(u8"tab.panel", u8"", OPT_LOCAL, SID_ERROR);
		}
	}

	return usefmt;
}

//The panel with the list of tabs on the left

private int tpl_columns = 16;
private int tabPanelAlignS = ALIGN_LEFT;

pub int
uiValidateTabpanelopt(S new) {
	if (!new) {
		return OK;
	}

	Unt new_align = ALIGN_LEFT;
	int new_columns = 20;

	S p = new;
	while (p[0] != ZERO) {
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
		}

		if (p[0] != ',' && p[0] != ZERO)
			return FAIL;
		if (p[0] == ',')
			++p;
	}
	tabPanelAlignS = new_align;
	tpl_columns = new_columns;

	portNewColumns();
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

//Return tabNr when clicking and dragging in tabpanel. UNT if not found.
pub Unt
get_tabNr_on_tabpanel(void) {
	Unt maxwidth = tabpanel_width();

	if (maxwidth == 0)
		return UNT;

	Unt curtab_row = 0;
	Unt tabNr = 0;
	drawTabpanelPart(TPLMODE_GET_CURTAB_ROW, 0, maxwidth, OUT &curtab_row, NULL);
	drawTabpanelPart(TPLMODE_GET_TAB_NR, 0, maxwidth, OUT &curtab_row, OUT &tabNr);

	return tabNr;
}

pub Boole
uiGetIsTabpanelRight() {
	return tabPanelAlignS == ALIGN_RIGHT;
}


//}}}
//{{{api functions

pub void
f_screenattr(Arr(Var) argvars, Var* returnVar) {
	Byte flags;

	int row = (int)varGetNumberChk(argvars, NULL) - 1;
	int col = (int)varGetNumberChk(argvars + 1, NULL) - 1;
	if (row < 0 || row >= screenLinesRowsG || col < 0 || col >= screenLinesColsG)
		flags = 0;
	else
		flags = mP.deco[mP.lineStart[row] + col].flags;
	returnVar->number = flags;
}

pub void
f_screenchar(Arr(Var) argvars, Var* returnVar) {
	int row = (int)varGetNumberChk(argvars, NULL) - 1;
	int col = (int)varGetNumberChk(argvars + 1, NULL) - 1;
	Unt c;
	if (row < 0 || row >= screenLinesRowsG || col < 0 || col >= screenLinesColsG)
		c = UNT;
	else {
		Byte buf[MB_MAXBYTES + 1];
		screen_getbytes(row, col, buf, NULL);
		c = mb_ptr2char(buf);
	}
	returnVar->number = c;
}

pub void
f_screenchars(Arr(Var) argvars, Var* returnVar) {
	allocReturnList(returnVar);

	int row = (int)varGetNumberChk(argvars, NULL) - 1;
	int col = (int)varGetNumberChk(argvars + 1, NULL) - 1;
	if (row < 0 || row >= screenLinesRowsG || col < 0 || col >= screenLinesColsG)
		return;

	Byte buf[MB_MAXBYTES + 1];
	screen_getbytes(row, col, buf, NULL);
	Unt pcc[MAX_COMBINED_SYMBOLS];
	Unt c = utfc_ptr2char(buf, pcc);
	list_append_number(returnVar->list, (Long)c);

	for (int i = 0; i < MAX_COMBINED_SYMBOLS && pcc[i] != 0; ++i)
		list_append_number(returnVar->list, (Long)pcc[i]);
}

//"screencol()" function. First column is 1 to be consistent with virtcol().
pub void
f_screencol(Arr(Var), Var* returnVar) {
	returnVar->number = screen_screencol() + 1;
}

pub void
f_screenrow(Arr(Var), Var* returnVar) {
	returnVar->number = screen_screenrow() + 1;
}

pub void
f_screenstring(Arr(Var) argvars, Var* returnVar) {
	Byte buf[MB_MAXBYTES + 1];

	returnVar->string = NULL;
	returnVar->tag = VAR_STRING;

	int row = (int)varGetNumberChk(argvars, NULL) - 1;
	int col = (int)varGetNumberChk(argvars + 1, NULL) - 1;
	if (row < 0 || row >= screenLinesRowsG || col < 0 || col >= screenLinesColsG)
		return;

	screen_getbytes(row, col, buf, NULL);
	returnVar->string = copyStr(buf);
}


//Scroll the screen up one line for displaying the next message line.
pub void
drawMsgScrollUp(void) {
	if (inEchoPortalG)
		return;
	//scrolling up always works
	drawDeleteLinesFromScreen(0, 0, 1, (int)visibleRowsG, 0, NULL);

	if (!can_clear(u8" ")) {
		//Scrolling up doesn't result in the right background. Set the
		//background here. It's not efficient, but avoids that we have to do it all over the code.
		fillRowsWithTwoChars(
			(int)visibleRowsG - 1, (int)visibleRowsG, 0, (int)visibleColsG, ' ', ' ',
			getFullDecoration(HILITE_MessageArea)
		);

		//Also clear the last char of the penultimate line if it was not cleared before to avoid
		//a scroll-up.
		if (mP.deco[mP.lineStart[visibleRowsG - 2] + visibleColsG - 1].hiId == 0) {
			fillRowsWithTwoChars(
				(int)visibleRowsG - 2, (int)visibleRowsG - 1, (int)visibleColsG - 1,
				(int)visibleColsG, ' ', ' ', getFullDecoration(HILITE_MessageArea)
			);
		}
	}
}

pub void
drawMsgSetCharAtOffset(Unt c, int off, ScreenCell cell) {
	if (c == ZERO) {
		mP.glif[off] = ' ';
		mP.composed[off] = ZERO;
	} else {
		//composing chars
		for (Unt i = 0; i + 1 < MAX_COMBINED_SYMBOLS; ++i) {
			composingP[MAX_COMBINED_SYMBOLS * off + i] = cell.chars[i + 1];
			if (cell.chars[i + 1] == 0)
				break;
		}
		if (c >= 0x80 || (MAX_COMBINED_SYMBOLS > 0 && composingP[MAX_COMBINED_SYMBOLS * off] != 0)) {
			mP.glif[off] = ' ';
			mP.composed[off] = c;
		} else {
			glifP[off] = c;
			mP.composed[off] = ZERO;
		}
	}
	mP.deco[off] = cellToDecoration(cell.deco.flags, cell.deco.fg, cell.deco.bg);
}

pub ColNr
drawGetScreenCol(int offset) {
	return columnP[offset];
}

pub ColNr
drawGetOffset(int row) {
	return mP.lineStart[row];
}

pub Boole
drawHasLines() {
	return mP.glif != null;
}

pub Byte
drawGetLine(int offset) {
	return mP.glif[offset];
}

pub S
drawGetLinesWithOffset(Unt row) {
	return mP.glif + mP.lineStart[row];
}

//}}}
//}}}
//{{{hilite groups
//{{{Hilite groups

private Text
keyName(HiKey kv, S s) {
	return (Text){.c = s + kv.start, .len = kv.end - kv.start};
}

private Text
keyOf(HiKeyValue kv, S s) {
	return (Text){.c = s + kv.start, .len = kv.keyEnd - kv.start};
}

private Text
valueOf(HiKeyValue kv, S s) {
	return (Text){.c = s + kv.keyEnd + 1, .len = kv.end - kv.keyEnd - 1};
}

private Boole
sliceCmpToConst0(Text a, Arr(char) b, Unt len) {
	return a.len == len && memcmp(a.c, b, len) == 0;
}
#define sliceCmpToConst(text, literal) sliceCmpToConst0(text, literal, sizeof(literal) - 1)

//{{{base definitions (colors, decoration types etc)

#define MAX_SYN_NAME   32

//must be sorted by the 'value' field because it is used by bsearch()!
private Kv decoKinds[] = {
	KEYVALUE_ENTRY(DECO_ALTERED_BG, "alteredBg"),
	KEYVALUE_ENTRY(DECO_BOLD, "bold"),
	KEYVALUE_ENTRY(DECO_INVERSE, "inverse"),
	KEYVALUE_ENTRY(DECO_ITALIC, "italic"),
	KEYVALUE_ENTRY(DECO_NONE, "NONE"),
	KEYVALUE_ENTRY(DECO_UNDERCURL, "undercurl"),
	KEYVALUE_ENTRY(DECO_UNDERLINE, "underdash"),
	KEYVALUE_ENTRY(DECO_UNDERLINE, "underline")
};

//this table is used to display hilite names in the correct order. keep in sync with decoKinds[]
private Kv* decoKindIndices[] = {
	decoKinds + 1,   //DECO_BOLD
	decoKinds + 7,   //DECO_UNDERLINE
	decoKinds + 5,   //DECO_UNDERCURL
	decoKinds + 6,   //DECO_UNDERDASH
	decoKinds + 3,   //DECO_ITALIC
	decoKinds + 2,   //DECO_INVERSE
	decoKinds,       //DECO_ALTERED_BG
	decoKinds + 4    //DECO_NONE
};

//length of all decoKinds names, plus commas, together (and a bit more)
#define MAX_DECO_LEN 60

#define COMBINE_DECORATIONS(d0, d1) ((((d1) & HL_NOCOMBINE) ? (d1) : (d0)) | (d1))

private Short countGroups;
private DictStringInt128* hiNames;

//}}}

private Arena* a;

pub void
initHilite() {
	a = createArena();

	decorationsG = alloc((countGroups + 10)*sizeof(Decoration));
	set_normal_colors();
	for (Unt i = 0; i < ARRAY_LENGTH(hilites); i++) {
		hilites[i].hiId = (HiliteId)i;
	}
}

////Reset all hiliting to the defaults. Removes all hiliting for the groups added by the user
//private void
//resetAllHilitesToDefaults(void) {
//  unletImpl(u8"g:colors_name", true);
//
//  // Clear all default hilite groups and load the defaults.
//  for (Short hiId = 0; hiId < countGroups; ++hiId)
//     clearHiliteWorker(hiId);
//  initHilite(true);
//  hiliteStarted();
//  redraw_later_clear();
//}

//Set the 'deco' field for the hilite group at index 'id'. 'arg' is deco name .
//Returns true if the decos are set.
private int
setDecoration(Text arg, OUT HiliteGroup* g) {
	Kv input = (Kv){.value = arg};
	Kv* entry = (Kv *)bsearch(
		&input, &decoKinds,
		ARRAY_LENGTH(decoKinds), sizeof(decoKinds[0]), cmp_keyvalue_value_ni
	);
	if (!entry) {
		showErrFmtMsg(_(e_illegal_value_str), arg);
		return false;
	}

	g->flags = entry->key;
	return true;
}

private Boole
getColorByName(OUT VTermColor* res, Text name) {
	if (name.len == 8
			&& name.c[7] >= '0' && name.c[7] < '8'
			&& eq(((Text){name.c, 7}), u8"regular")
	) {
		*res = name.c[7] - '0';
		return true;
	} ei (name.len == 7
			&& name.c[6] >= '0' && name.c[6] < '8'
			&& eq(((Text){name.c, 6}), u8"bright")
	) {
		*res = (name.c[7] - '0') + 8;
		return true;
	} ei (name.len == 3
			&& ISDIGIT(name.c[0])
			&& ISDIGIT(name.c[1])
			&& ISDIGIT(name.c[2])
	) {
		*res = 16 + (name.c[0] - '0')*36 + (name.c[1] - '0')*6 + (name.c[2] - '0');
		return true;
	} ei ((name.len == 5 || (name.len == 6 && ISDIGIT(name.c[5])))
			&& ISDIGIT(name.c[4])
			&& eq(((Text){name.c, 4}), u8"grey")
	) {
		*res = 232 + ((name.len == 5) ? (name.c[4] - '0') : ((name.c[4] - '0')*10 + name.c[5] - '0'));
		return true;
	}
	return false;
}

//Set the foreground color for the hilite group at 'id'. Return true if the color is set
private Boole
setForeground(HiliteGroup* group, Text arg){
	if (getColorByName(&(group->fg), arg)) {
		group->fieldPresence |= HI_HAS_FG;
		return true;
	}
	return false;
}

//Set the background color for the hilite group at 'id'. Returns true if the color is set
private Boole
setBackground(HiliteGroup* group, Text arg){
	if (getColorByName(&(group->bg), arg) ) {
		group->fieldPresence |= HI_HAS_BG;
		return true;
	}
	return false;
}

//Set the underline/undercurl color for the hilite group at 'id'.
//Return true if the color is set.
private Boole
setUnderline(OUT HiliteGroup* group, Text arg) {
	if (getColorByName(&(group->under), arg)) {
		group->fieldPresence |= HI_HAS_UNDER;
		return true;
	}
	return false;
}

//{{{printing hilite groups

private S
printColor(OUT Byte buf[static 4], VTermColor color) {
	sprintf((char *)buf, "%d", color);
	return buf;
}

//Print a hilite group to messages
private void
printHilite(HiliteGroup* group) {
	if (gotInterruptG || message_filtered(group->name.c))
		return;
	printHiliteHeaderNew(group);
	Byte buf[4];
	if (group->fieldPresence != 0)  {
		//Note: Keep this in sync with expandHiliteGroup().
		printHiliteDeco(group);
		msg_outtrans(printColor(OUT buf, group->fg));
		msg_outtrans(printColor(OUT buf, group->bg));
		msg_outtrans(printColor(OUT buf, group->under));
	} else {
		msg_outtrans(u8"CLEARED");
	}
	if (group->link) {
		msgPutsDeco(u8"links to", getDecoFlags(HILITE_Directories));
		msg_putchar(' ');
		msg_outtrans(hilites[group->link].name.c);
	}

	if (p_verbose > 0)
		lastSetMsg(group->script_ctx);
}

//Prints the decorations content of a hilite group to Messages
private void
printHiliteDeco(HiliteGroup* group){
	int decoId = group->flags;
	if (decoId == 0) {
		return;
	}
	Byte buf[MAX_DECO_LEN];
	Unt resLen = 0;
	for (Unt i = 0; i < ARRAY_LENGTH(decoKindIndices); ++i) {
		if (decoId & decoKindIndices[i]->key) {
			if (resLen > 0) {
				STRCPY(buf + resLen, u8",");
				resLen++;
			}
			STRCPY(buf + resLen, decoKindIndices[i]->value.c);
			resLen += decoKindIndices[i]->value.len;
		}
	}
	buf[resLen] = ZERO;
	msg_outtrans(buf);
}

private int
comparerByGroupName(void const* a, void const* b) {
	return STRCMP(((HiliteGroup*)a)->name.c, ((HiliteGroup*)b)->name.c);
}

private void
printAllHiliteGroups() {
	Arena* a = createArena();
	Arr(HiliteGroup) sortedGroups = allocateArray(countGroups, HiliteGroup, a);
	memcpy(sortedGroups, hilites, sizeof(HiliteGroup) * countGroups);
	qsort(sortedGroups, countGroups, sizeof(HiliteGroup), comparerByGroupName);
	for (int i = 0; i < countGroups; ++i) {
		//TODO: only call when the group has decos set?
		printHilite(sortedGroups + i);
	}

	deleteArena(a);
}

private void
printHiliteHeaderNew(HiliteGroup* group){
	msg_putchar('\n');
	msg_outtrans(group->name.c);
	int endcol = 15;
	if (visibleColsG <= (Long)endcol)   //avoid hang for tiny window
		endcol = (int)(visibleColsG - 1);

	msg_advance(endcol);

	//Show how the decos look.
	msgPutsDeco(u8"oOo", group->flags);
	msg_putchar(' ');
}

private Boole
printHiliteHeaderWorker(
	int didHeader,   //did header already
	int lineLen,      //length of the part of the line that has been printed already
	HiliteGroup* group
){
	int endcol = 19;
	Boole newline = true;
	int name_col = 0;

	if (!didHeader) {
		msg_putchar('\n');
		if (gotInterruptG)
			return true;
		msg_outtrans(group->name.c);
		name_col = msgColG;
		endcol = 15;
	} ei (msgColG + lineLen + 1 >= visibleColsG) {
		msg_putchar('\n');
		if (gotInterruptG)
			return true;
	} else {
		if (msgColG >= endcol)   //wrap around is like starting a new line
			newline = false;
	}

	if (msgColG >= endcol)   //output at least one space
		endcol = msgColG + 1;
	if (visibleColsG <= (Long)endcol)   //avoid hang for tiny window
		endcol = (int)(visibleColsG - 1);

	msg_advance(endcol);

	//Show "xxx" with the decos.
	if (didHeader) {
		if (endcol == visibleColsG - 1 && endcol <= name_col)
			msg_putchar(' ');
		msgPutsDeco(u8"xxx", group->flags);
		msg_putchar(' ');
	}
	return newline;
}

//Output the syntax group header. Return true when started a new line.
private Boole
printHiliteHeader(
	int didHeader,   //did header already
	int lineLen,     //length of the part of the line that has been printed already
	HiliteId hiId
){
	HiliteGroup* group = hilites + (Unt)hiId;
	return printHiliteHeaderWorker(didHeader, lineLen, group);
}


//}}}

//Handle ":hilite {from} link={to}" command.
private Boole
linkHilite(HiliteGroup* group, Text toName) {
	clearHiliteWorker(OUT group);

	Short toId = hiliteGroupByName(toName);
	if (toId == HILITE_NULL) {
		return false;
	}

	group->link = toId;
	group->script_ctx = scriptPosG;
	group->script_ctx.lineNr += SOURCING_LNUM;
	group->fieldPresence |= HI_IS_LINK;
	redraw_all_later(UPD_SOME_VALID);
	return true;
}

private HiliteKey
parseHiliteKey(Text key) {
	HiliteKey retVal;
	if (sliceCmpToConst(key, "deco")) {
		retVal = DECO;
	} ei (sliceCmpToConst(key, "fg")) {
		retVal = FG;
	} ei (sliceCmpToConst(key, "bg")) {
		retVal = BG;
	} ei (sliceCmpToConst(key, "under")) {
		retVal = UNDER;
	} ei (sliceCmpToConst(key, "link")) {
		retVal = LINK;
	} else {
		retVal = KEY_PARSE_ERROR;
	}
	return retVal;
}

//Write the info from a hilite group to the corresponding decoration in decorationsG
private Decoration
writeToDecoration(HiliteGroup* restrict g) {
	Decoration deco;
	deco.fg = g->fg;
	deco.bg = g->bg;
	deco.under = g->under;
	deco.flags = g->flags;
	deco.fieldPresence = g->fieldPresence;
	deco.hiId = (Short)g->hiId;
	return deco;
}

//Fill the keys and kvs arrays for a hilite expression
//After the call, keys and kvs are terminated by structs with start = SHORT.
//In case of parse error, keys[0].start = SHORT - 1.
private void
parseHiliteArgs(OUT HiKey keys[static 3], OUT HiKeyValue kvs[static 5], S line) {
	Byte posEquals = 255; //set when "=" is encountered
	Byte posStart = 0;
	Byte indKeys = 0;
	Byte indKvs = 0;
	for (S p = skipSpace(line); ;) {
		if (*p == ZERO || *p == ' ') {
			if (posEquals != 255) { //we've met "="
				if (indKvs == 4) {
					goto finalize;
				} ei (posEquals == posStart || p - line == posEquals + 1) {
					showErrFmtMsg(_(e_unexpected_equal_sign_str), line);
					goto errorOut;
				}

				kvs[indKvs] = (HiKeyValue){.start = posStart, .keyEnd = posEquals, .end = p - line};
				indKvs++;
			} else {
				if (indKeys == 2) {
					goto finalize;
				}
				keys[indKeys] = (HiKey){.start = posStart, .end = p - line};
				indKeys++;
			}
			p = skipSpace(p);
			if (*p == ZERO) {
				goto finalize;
			}
			posStart = (Short)(p - line);
			posEquals = 255;
		} else {
			if (*p == '=') {
				posEquals = (Short)(p - line);
			}
			p++;
		}
	}

finalize:
	kvs[indKvs] = (HiKeyValue){.start = SHORT};
	keys[indKeys] = (HiKey){.start = SHORT};
	return;

errorOut:
	keys[0] = (HiKey){.start = SHORT - 1};
}

//Handle the ":highlight .." command.
//:highlight Foo - print the hilite group
//:highlight Foo clear
//:highlight Foo link=Bar
//:highlight Foo fg=blue bg=#abcdef
//"init" is true when building the default hilite groups, false when called in script/commline
pub void
doHilite(S line, Boole forceit, Boole init) { //true when called for initializing
	Boole error = false;

	//If no argument, list current groups
	if (!init && endsComm(line)) {
		printAllHiliteGroups();
		return;
	}

	HiKey keys[3]; //up to two keys, the group name & optionala "none"
	HiKeyValue kvs[5]; //up to 4 key-values: "fg", "bg", "under" and "deco", or the single "link"
	parseHiliteArgs(OUT keys, OUT kvs, line);
	if (keys[0].start == SHORT || keys[0].start == SHORT - 1) {
		showErrFmtMsg(_(e_illegal_argument_str_3), line);
		return;
	}

	//Isolate the name.
	Text groupName = keyName(keys[0], line);
	HiliteId hiId = keys[0].start < SHORT ? hiliteGroupByName(groupName) : HILITE_NULL;

	if (hiId == HILITE_NULL) {
		showErrFmtMsg(_(e_hilite_group_name_not_found_str), line);
		return;
	}

	HiliteGroup* group = hilites + hiId;

	//":highlight {group-name}": just list hiliting for one group and exit.
	if (kvs[0].start == SHORT) {
		printHilite(group);
		return;
	}

	//Clear the highlighting for ":hi clear {group}" and ":hi clear".
	if (forceit || init) {
		clearHiliteWorker(OUT group);
	}
	group->fieldPresence &= ~HI_IS_LINK;
	for (HiKeyValue* kv = kvs; kv->start != SHORT && !error; kv++) {
		Text keyStr = keyOf(*kv, line);
		HiliteKey key = parseHiliteKey(keyStr);
		if (key == KEY_PARSE_ERROR) {
			error = true;
			break;
		}
		Text val = valueOf(*kv, line);
		switch (key) {
		case DECO: {
			if (!setDecoration(val, OUT group)) {
				error = true;
			}
			break;
		}
		case FG: {
			if (!setForeground(OUT group, val))
				error = true;
			break;
		}
		case BG: {
			if (!setBackground(OUT group, val))
				error = true;
			break;
		}
		case UNDER: {
			if (!setUnderline(OUT group, val))
				error = true;
			break;
		}
		case LINK: {
			if (kv != kvs || kvs[1].start != SHORT) { //if "link" is present, it must be alone
				showErrFmtMsg(_(e_illegal_argument_str_3), keyStr);
				error = true;
				break;
			}
			if (!linkHilite(group, val)) {
				showErrFmtMsg(_(e_hilite_group_name_not_found_str), val.c);
				error = true;
			}
			break;
		}
		default:
			showErrFmtMsg(_(e_illegal_argument_str_3), keyStr);
			error = true;
			break;
		}
	}

	if (error) {
		showErrFmtMsg(_(e_hilite_group_name_not_found_str), line);
		return;
	}

	decorationsG[group->hiId] = writeToDecoration(group);

	group->script_ctx = scriptPosG;
	group->script_ctx.lineNr += SOURCING_LNUM;

	if (!updatingScreenG)
		redraw_all_later(UPD_NOT_VALID);
	need_highlight_changed = true;
}

//Clear hiliting for one group.
private void
clearHiliteWorker(OUT HiliteGroup* g) {
	g->fieldPresence = 0;
	g->flags = 0;
	//Since we set the default link, set the location to where the default link was set.
	g->script_ctx = g->deflink_sctx;
}

//Set the normal foreground and background colors according to the "Normal" hiliting group.
private void
set_normal_colors(void) {
	Decoration deco = getFullDecoration(HILITE_None);
	//If the normal fg or bg color changed, a complete redraw is required.
	if (defaultFgColorG != deco.fg || defaultBgColorG != deco.bg) {
		defaultFgColorG = deco.fg;
		defaultBgColorG = deco.bg;
		drawSetMustRedraw(UPD_CLEAR);
	}
}

//Return "1" if hilite group "id" has deco "flag". Return NULL otherwise.
//private S
//hiliteHasFlag(HiliteGroup* g, Byte flag){
//  return ((g->flags & flag) != 0) ? u8"1" : null;
//}

//Lookup a hilite group name and return its ID. If it is not found, HILITE_NULL is returned.
pub Short
hiliteGroupByName(Text name) { //:hiliteGroupByName
	return getOrDefault(name, (Short)HILITE_NULL, hiNames);
}

//Lookup a hilite group name and return its decos. Return zero if not found.
pub Decoration
decosByHiliteName(Text name) {
	Short hiId = hiliteGroupByName(name);
	return hiId != HILITE_NULL ? getFullDecoration(hiId) : EMPTY_DECO;
}

//Return true if hilite group "name" exists.
pub Boole
hiliteExists(Text name) {
	return (hiliteGroupByName(name) < (Short)HILITE_NULL);
}

//Return the name of hilite group "id". When not a valid ID return an empty string.
pub S
syn_id2name(Unt id) {
	if (id >= countGroups)
		return u8"";
	return hilites[id].name.c;
}

//Translate a group ID to hilite decos. Precondition: "hl_id" must be > 0
pub Byte
decorationByHiliteId(Short hiId) {
	Short resolvedId = hiResolveLinks(hiId);
	assert(resolvedId < (Short)HILITE_NULL);
	return hilites[resolvedId].flags;
}

//Get the colors and decos for a group ID. NOTE: the colors will be regular0 when not set
pub Byte
syn_id2colors(Short hiId, OUT VTermColor* fgp, OUT VTermColor* bgp) {
	Short resolvedId = hiResolveLinks(hiId);
	assert(resolvedId < HILITE_NULL);
	Decoration deco = getFullDecoration(resolvedId);

	*fgp = deco.fg;
	*bgp = deco.bg;
	return deco.flags;
}

//Translate a group ID to the final group ID (following links). hiId must be != HILITE_NULL
private Short
hiResolveLinks(HiliteId hiId) {
	//Follow links until there is no more. Look out for loops! Break after 100 links.
	for (int depth = 0; depth < 100; depth++) {
		HiliteGroup* group = hilites + (Short)hiId;
		if ((group->fieldPresence & HI_IS_LINK) == 0)
			break;
		hiId = group->link;
	}
	return hiId;
}

//Translate a group to the final group id (following links)
private HiliteGroup*
resolveLinksByGroup(HiliteGroup* group) {
	for (; group->link; group = hilites + group->link)
		{}
	return group;
}

//context for :highlight <group> <arg> expansion
//typedef struct {
//  int expand_hi_synid;       // ID for hilite group being completed
//  int expand_hi_equal_col; // column where the '=' is
//  int expand_hi_include_orig;       // whether to fill the existing current value or not
//  S expandCurrValue;   // the existing current value
//  DictIterator expand_colornames_iter;   // iterator for looping through v:colornames
//} HiExpand;
//private HiExpand hiExpandS = {};

//Handle command line completion for :highlight command.
pub void
setCompletionContextInHiliteCommand(OUT Expand* xp, S arg) {
	//Default: expand group names
	xp->context = EXPAND_HILITE_GROUP;
	xp->input = mbText(arg);
	hiComplIncludeNoneG = 0;
	hiComplIncludeLinkG = 2;
	hiComplIncludeDefaultG = 1;
}

//{{{ auto-completion (expansion)

//Function given to expandGeneric() to obtain the list of group names.
pub Text
getHiliteGroupName(Expand*, int id) {
	Short hiId = (Short)id;
	if (hiId == HILITE_NULL)
		return (Text){null, 0};
	ei (hiId == countGroups && hiComplIncludeNoneG != 0)
		return text(u8"NONE");
	ei (hiId == countGroups + hiComplIncludeNoneG && hiComplIncludeDefaultG != 0)
		return text(u8"default");
	ei (hiId == countGroups + hiComplIncludeNoneG + hiComplIncludeDefaultG
				&& hiComplIncludeLinkG != 0
	)
	 return text(u8"link");
	ei (hiId == countGroups + hiComplIncludeNoneG + hiComplIncludeDefaultG + 1
				&& hiComplIncludeLinkG != 0
	)
		return text(u8"clear");
	return hilites[hiId].name;
}

pub S
getHiliteGroupNameAsCString(Expand *xp, int id) {
	return getHiliteGroupName(xp, (Short)id).c;
}

//Command-line expansion for :hi {group-name} <args>...
pub int
expandHiliteGroup(
	S pattern,
	Expand* xp,
	RegMatch* rmp,
	OUT ExpandMatch* matches
){
	return expandGeneric(
		pattern,
		xp,
		rmp,
		&getHiliteGroupNameAsCString,
		false,
		OUT matches
	);
}

//}}}

//Convert each of the hilite deco bits (bold, standout, underline,
//etc.) set in 'hlattr' into a separate boolean item in a Dictionary with the deco name as the key
private Bag *
getDecorationDict(int hlDeco) {
	Bag* dict = allocBag();
	for (int i = 0; i < (int)ARRAY_LENGTH(decoKindIndices); ++i) {
		if (hlDeco & decoKindIndices[i]->key) {
			bagAdd_bool(dict, decoKindIndices[i]->value.c, VVAL_TRUE);
		}
	}

	return dict;
}

//Return the contents of the hilite group at index 'hl_idx' as a
//Dictionary. If 'resolveLinks' is true, then resolves the hilite group links recursively
private Bag*
toDict(Short hiId, int resolveLinks) {
	Bag* dict = allocBag();

	HiliteGroup* group = hilites + hiId;

	if (bagAddString(dict, u8"name", group->name.c) == FAIL
			|| bagAddNumber(dict, u8"id", hiId) == FAIL)
		goto error;

	group = resolveLinks ? resolveLinksByGroup(group) : group;

	if (group->flags != 0) {
		Bag* deco = getDecorationDict(group->flags);
		if (deco && bagAddBag(dict, u8"deco", deco) == FAIL)
			goto error;
	}
	Byte buf[4];

	if ((group->fieldPresence & HI_IS_LINK) != 0) {
		Text linkName = hilites[group->link].name;
		if (linkName.len > 0 && bagAddString(dict, u8"linksto", linkName.c) == FAIL)
			goto error;
	} else {
		if ((group->fieldPresence & HI_HAS_FG) != 0)
			bagAddString(dict, u8"fg", printColor(OUT buf, group->fg));
		if ((group->fieldPresence & HI_HAS_BG) != 0)
			bagAddString(dict, u8"bg", printColor(OUT buf, group->bg));
		if ((group->fieldPresence & HI_HAS_UNDER) != 0)
			bagAddString(dict, u8"under", printColor(OUT buf, group->under));
	}

	if (bagSize(dict) == 2)
		//If only 'name' is present, then the hilite group is cleared.
		bagAdd_bool(dict, u8"cleared", VVAL_TRUE);

	return dict;

error:
	eeglFree(dict);
	return NULL;
}

//"hlget([name])" function
//Return the decos of a specific hilite group (if specified) or all the hilite groups
pub void
f_hlget(Arr(Var) argvars, OUT Var* returnVar) {
	allocReturnList(returnVar);

	if (check_for_opt_string_arg(argvars, 0) == FAIL
			|| (argvars[0].tag != VAR_UNKNOWN && check_for_opt_bool_arg(argvars, 1) == FAIL)
	)
		return;

	S hlarg = NULL;
	Boole resolveLinks = false;
	if (argvars[0].tag != VAR_UNKNOWN) {
		//hilite group name supplied
		hlarg = convertVarToStringSingleUse(&argvars[0]);
		if (!hlarg)
			return;

		if (argvars[1].tag != VAR_UNKNOWN) {
			Boole error = false;
			resolveLinks = varGetNumberChk(argvars + 1, OUT &error);
			if (error)
				return;
		}
	}

	List* list = returnVar->list;
	for (Short i = 0; i < countGroups && !gotInterruptG; ++i) {
		if (!hlarg || eq(hilites[i].name, hlarg)) {
			Bag* bag = toDict(i, resolveLinks);
			if (bag)
				listAppendBag(list, bag);
		}
	}
}

pub VTermDeco
getDecoFlags(Short hiId) {
	if (hiId == HILITE_NULL) {
		return 0;
	}
	return hilites[hiId].flags;
}

pub Decoration
getFullDecoration(Short hiId) {
	Short resolvedId = hiResolveLinks(hiId);
	HiliteGroup* g = hilites + resolvedId;
	return (Decoration) {
		.fg = g->fg, .bg = g->bg, .under = g->under, .flags = g->flags,
		.fieldPresence = g->fieldPresence, .hiId = hiId
	};
}

pub Boole
decoEq(Decoration a, Decoration b) {
	return a.flags == b.flags && a.hiId == b.hiId;
}

//}}}
//{{{api

//";echohl {name}".
pub void
c_echohl(Invocation* invo) {
	echoDecoFlagsG = hilites[getOrDefault(mbText(invo->arg), HILITE_NULL, hiNames)].flags;
}

//"hilite(name)" function
pub void
f_hlID(Arr(Var) argvars, OUT Var* returnVar) {
	returnVar->number = hiliteGroupByName(mbText(tv_get_string(&argvars[0])));
}

//"hiliteExists()" function
pub void
f_hlexists(Arr(Var) argvars, OUT Var* returnVar) {
	returnVar->number = hiliteExists(mbText(tv_get_string(&argvars[0])));
}

//}}}
//}}}
