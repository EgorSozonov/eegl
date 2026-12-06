//EEGL - the Extensible development Environment for GNU/Linux
//Licensed under GPLv3, see the LICENSE file (c) Egor Sozonov

//## draw.c: drawing text lines to the screen

#include "base.h"
#include "eegl.h"
#include "h/data.h"
#include "h/book.h"
#include "h/input.h"
#include "h/diff.h"
#include "h/do.h"
#define AVOID_DUPLICATION
#include "h/draw.h"
#undef AVOID_DUPLICATION
#include "h/eval.h"
#include "h/fileio.h"
#include "h/location.h"
#include "h/message.h"
#include "h/motor.h"
#include "h/option.h"
#include "h/portal.h"
#include "h/regexp.h"
#include "h/script.h"
#include "h/strings.h"
#include "h/ui.h"
#include "h/wheel.h"
#include "h/window.h"

#include <assert.h> //for assert()
#include <libintl.h> //for gettext
#include <string.h> //for strlen(), memcmp()
//#include <stddef.h> //for offsetof

//used for @hlsearch hilite matching
private Match screenSearchP;

//{{{types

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

//structure with variables passed between drawLineOnScreen() and other functions
typedef struct {
	Byte state;   //what to draw next. DRAWING_* constants in this file

	LineNr lnum;      //line number to be drawn

	int startrow;     //first row in the portal to be drawn
	int endRow;

	int row;          //row in the portal, excl windowRow
	int screen_row;   //row on the screen, incl windowRow

	long vcol;        //virtual column, before wrapping
	int col;          //visual column on screen, after wrapping
	int virtualOffset;//offset for virtual text
	int eol_hl_off;   //1 if hilited char after EOL
	Unt off;          //offset in screenTextP/screenDecosP where we insert characters
	S ptr;            //current position in text line
	S line;           //current text line start

	Decoration portalDeco;  //background for the whole portal, except margins and "~" lines.
	Decoration cursorlineDeco; //set when @cursorline active
	Decoration lineDeco;   //for the whole line, includes @cursorline
	Unt flushFlags;   //flags for drawFlushLine()
	int fromcol;      //start of inverting
	int tocol;        //end of inverting

	int textPropAbove_count;

	Decoration charDeco; //decorations for the next character

	Text extraBytes;      //virtual text. This is only used when c_extra and c_final are ZERO
	Decoration extraDeco; //decorations for extraBytes, should be combined with portalDeco if
						       //needed
	Unt c_extra;   //extra chars, virtual text
	Unt c_final;   //final char, mandatory if set
	Boole textPropHasExtra; //extraBytes.len set for textprop
	Boole start_extra_for_textprop; //textPropHasExtra was just set

	//saved "extra" items for when state becomes DRAWING_TEXT (again)
	int saved_n_extra;

	Text savedExtra;
	Decoration saved_extraDeco;
	int saved_toSkipBeforeDeco;
	Boole saved_extra_for_textprop;
	int saved_c_extra;
	int saved_c_final;
	Decoration saved_charDeco;

	Byte extra[4 + MB_MAXBYTES]; //relative line num must fit in here, as well any text sign

	Unt diff_hlf;      //type of diff hiliting
	int filler_lines;  //nr of filler lines to be drawn
	int filler_todo;   //nr of filler lines still to do + 1
	SignHilite signHilites;
	//do consider wrapping in linebreak mode only after encountering a non whitespace char
	Boole needLinebreak;
	Unt textPropNext;  //next text property to use
	Boole syntaxHilitingOn;
	int* anyEmsgSave;
	int cellsToSkip;   //nr of cells to skip for leftCol or skipCol
	long bufferLen;    //length of the currently built part of the text line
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
	int fromcol_prev; //start of inverting after cursor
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
	Decoration charDecoSaved;
	Boole textPropFlags;
	int numDecoCells;
	Boole textPropAbove;
	int didLineDeco;
	Boole resetOverlayDeco;
	long vcol_prev;
	Decoration multiDeco;

	int skippedCells;  //nr of skipped cells for virtual text to be added to m.vcol later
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
	int deflink;   //default link; restored in clearHiliteWorker()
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


pub
#define TPLMODE_GET_CURTAB_ROW 0 //set pcurtab_row. don't redraw tabpanel.
#define TPLMODE_GET_TAB_NR     1 //set ptabNr. don't redraw tabpanel.
#define TPLMODE_REDRAW         2 //redraw tabpanel.

#define TPL_FILLCHAR      ' '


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
//{{{@@forward declarations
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
private void drawVerticalSeparator(Portal* po, int row);
private int statusline_row(Portal* po);
private void startDrawingHilite(Short hiId);
private void statusLineOrRuler(Portal* po, Boole draw_ruler);
private int utfc_char2bytes(int off, S buf);
private Boole screen_comp_differs(int off, Unt* characterCombiner);
private void start_search_hl(void);
private void charToScreen(Unt off, int row, int col);
private void redraw_block(int row, int end, Portal* po);
private void space_to_screenline(int off, Byte decoFlags);
private void clear_tabInds(void);
private int screenclear2(Boole doclear);
private void lineclear(unsigned off, int width, Unt hiId);
private void lineinvalid(Unt off, int width);
private void linecopy(int to, int from, Portal* po);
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
private int get_encoded_char_adv(Byte **p);
private S field_value_err(OUT ErrBuilder* errb, S fmt, S field);
private void statusLineCustom(Portal* po);
private int text_to_screenline(Portal* po, S text, int col);
private void copyTextWithDecos(int off, S buf, int len, char flags);
private LineNr visibleLineDistanceFromCursor(Portal* po, LineNr lnum);
private void drawFoldedLine(Portal* po, Long foldCount, FoldInfo* foldinfo, LineNr lnum, int row);
private void drawPortal(Portal* po, UpdatePortalInfo u);
private void updatePortal(Portal* po, OUT Boole* didUpdateOnePortal);
private void overlayDeco(OUT Decoration* baseDeco, DecoOvInternal overlayingDeco);
private int useCursorLineHilite(Portal* po, LineNr lnum);
private void drawSignOrPad(Portal* po, DrawCtx* m);
private void drawLineNumber(OUT DrawCtx* m, Portal* po);
private void showbreakAndFiller(Portal* po, DrawCtx* m);
private int textprop_size_after_trunc(
	Portal* po,
	int padding,
	OUT Text* extra
);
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
private void do_by_tplmode(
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
//{{{low level

//TERMINOLOGY
//rowT  row within text
//rowWr wrapped row
//rowWi row within window
//rowPo row within current portal

private Arr(Decoration) screenDecosP = null;
private Arr(ColNr) screenColS = null;

//Flag for each line whether it wraps to the next line.
private Arr(Boole) lineWrapsP = null;   //line wraps to next line
private int isScreenClearedP = false;   //has screen been cleared? yes/no/maybe
private Boole avoidLineInsertionS = false; //don't insert lines
private int rulerColP;      //column for ruler

//Flag that is set when drawing for a callback, not from the main command loop.
private int redrawingForCallbackS INIT(= 0);

//The characters that are currently on the screen are kept in screenTextP[].
//It is a single block of characters, the size of the screen plus one line.
//The decorations for those characters are kept in ScreenDecosG[].
//The virtual column in the line is kept in ScreenCols[].
//
//"lineStartsP[n]" is the offset from ScreenLines[] for the start of line 'n'.
//That value is used for ScreenLinesUC[], screenDecosP[] and ScreenCols[].
//Note: before the screen is initialized, these can be null.
private S screenTextP = null;
private Arr(Unt) lineStartsP = null;

//Lower level code for displaying on the screen.
//
//Output to the screen (console, terminal emulator) is minimized
//by remembering what is already on the screen, and only updating the parts that changed.
//
//screenTextP[off]  Contains a copy of the whole screen, as it is currently displayed
//                  (excluding text written by external commands).
//Dimensions: (visibleRowsG + 1) x visibleColumnsG
//
//screenDecosP[off] Contains the associated (drawn) decorations.
//screenColS[off]   Contains the virtual columns in the line. -1 means not available or before
//                  buffer text.
//
//
//Multi-byte characters are converted to Unicode and stored in screenLinesUCG[].
//screenTextP[] contains the first byte only. For an ASCII character without composing chars
//screenLinesUCG[] will be 0 and screenLinesCG[][] is not used.
//When the character occupies two display cells, the next byte in screenTextP[] is 0.
//screenLinesCG[][] contain up to 'maxcombine' composing characters (drawn on top of the first
//character). There is 0 after the last one used.
//
//The screen_*() functions write to the screen and handle updating screenTextP[].

//One screen line to be displayed.  Points into screenTextP.
private S currScreenLineS = null;

private Arr(Unt) screenLinesCG; //for composing characters. Blocks of MAX_COMBINED_SYMBOLS nums


//Using Unicode characters, the character in ScreenLinesUC[] contains the Unicode for
//the character at this position, or ZERO when the character in ScreenLines[] is to be
//used (ASCII char). The composing characters are to be drawn on top of the original character.
//ScreenLinesC[0][off] is only to be used when ScreenLinesUC[off] != 0.
private Arr(Unt) screenLinesUCG;   //decoded UTF-8 characters

//The decorations that are actually active for writing to the screen.
private Decoration activeDecoP;
private Decoration defaultDecoP;

//Ugly global: overrule decoration used by charToScreen()
private VTermDeco screen_charDeco = DECO_NONE;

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
//Only to be used when screenLinesUCG[offFrom] != 0.
private Boole
comp_char_differs(int offFrom, int offTo) {
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (screenLinesCG[MAX_COMBINED_SYMBOLS*offFrom + i]
				!= screenLinesCG[MAX_COMBINED_SYMBOLS*offTo + i]
		)
			return true;
		if (screenLinesCG[MAX_COMBINED_SYMBOLS*offFrom + i] == 0)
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
			 && (   screenTextP[from] != screenTextP[to]
				  || screenDecosP[from].flags != screenDecosP[to].flags
				  || screenLinesUCG[from] != screenLinesUCG[to]
				  || (screenLinesUCG[from] != 0 && comp_char_differs(from, to))
				 )
	);
}

//Return the index in screenTextP[] for the current screen line.
pub int
screen_get_current_line_off(void) {
	return (int)(currScreenLineS - screenTextP);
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

//flags for drawFlushLine()
pub
#define SLF_POPUP      1
#define SLF_INC_VCOL   2

//Flush one "cooked" screen line to the screen, but only the characters that have actually
//changed. Handle insert/delete character. "coloff" gives the first column on the screen for
//this line. "endcol" gives the columns where valid characters are. "clear_width" is the width
//of the portal. It's > 0 if the rest of the line needs to be cleared, negative otherwise.
//"flags" can have bits:
//SLF_POPUP        popup portal
//SLF_INC_VCOL:    When false, use "last_vcol" for screenColS[] of the columns to clear.
//  When true, use an increasing sequence starting from "last_vcol + 1" for
//  screenColS[] of the columns to clear.
pub void
drawFlushLine(
	int row,
	int coloff,
	int endcol,
	int clear_width,
	ColNr last_vcol,
	Unt flags
){
	int col = 0;
	Boole force = false;   //force update rest of the line
	int clear_next = false;

	//Check for illegal row and col, just in case.
	if (row >= visibleRowsG)
		row = visibleRowsG - 1;
	if (endcol > visibleColsG)
		endcol = visibleColsG;

	Unt offFrom = (Unt)(currScreenLineS - screenTextP);
	Unt offTo = lineStartsP[row] + coloff;

	//First char of a popup portal may go on top of the right half of a double-wide character.
	//Clear the left half to avoid it getting the popup portal background color.
	if (coloff > 0
			&& screenTextP[offTo] == 0
			&& screenLinesUCG[offTo - 1] != 0
			&& mb_char2cells(screenLinesUCG[offTo - 1]) > 1
	){
		screenTextP[offTo - 1] = ' ';
		screenLinesUCG[offTo - 1] = 0;
		charToScreen(offTo - 1, row, col + coloff - 1);
	}

	//redrawThis for next character
	Boole redrawNext = charNeedsRedraw(offFrom, offTo, endcol - col);
	while (col < endcol) {
		Boole redrawThis = redrawNext; //does character need redraw?
		redrawNext = force || charNeedsRedraw(offFrom + 1, offTo + 1, endcol - col - 1);

		if (redrawThis && !skipForPopup(row, col + coloff)) {
			//Actual text drawing
			screenTextP[offTo] = screenTextP[offFrom];
			screenLinesUCG[offTo] = screenLinesUCG[offFrom];
			if (screenLinesUCG[offFrom] != 0) {
				for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
					screenLinesCG[MAX_COMBINED_SYMBOLS*offTo + i]
						= screenLinesCG[MAX_COMBINED_SYMBOLS*offFrom + i];
				}
			}
			screenDecosP[offTo] = screenDecosP[offFrom];
			charToScreen(offTo, row, col + coloff);
		}

		screenColS[offTo] = screenColS[offFrom];
		offTo++;
		offFrom++;
		col++;
	}

	if (clear_next && !skipForPopup(row, col + coloff)) {
		//Clear the second half of a double-wide character of which the left
		//half was overwritten with a single-wide character.
		screenTextP[offTo] = ' ';
		screenLinesUCG[offTo] = 0;
		charToScreen(offTo, row, col + coloff);
	}
	if (clear_width <= 0)
		return;

	//blank out the rest of the line
	while (col < clear_width
			&& screenTextP[offTo] == ' '
			&& screenDecosP[offTo].flags == 0
			&& screenLinesUCG[offTo] == 0
	){
		screenColS[offTo] = (flags & SLF_INC_VCOL) ? ++last_vcol : last_vcol;
		++offTo;
		++col;
	}
	if (col < clear_width) {
		fillRowsWithTwoChars(
				row, row + 1, col + coloff, clear_width + coloff, ' ', ' ', defaultDecoP
		);
		while (col < clear_width) {
			screenColS[offTo++] = (flags & SLF_INC_VCOL) ? ++last_vcol : last_vcol;
			++col;
		}
	}

	//portal separator
	if ((flags & SLF_POPUP) == 0) {
		//For a portal that has a right neighbor, draw the separator char
		//to the right of the portal contents. But not on top of a popup portal.
		if (coloff + col < (int)firstPor->windowCol + (int)topframeG->width) {
			if (skipForPopup(row, col + coloff))
				return;

			Decoration deco;
			Unt c = fillchar_vsep(OUT &deco);
			if (screenTextP[offTo] != (Byte)c
				|| (screenLinesUCG[offTo] != (c >= 0x80 ? c : 0))
				|| getDecoFlags(screenDecosP[offTo].hiId) != deco.flags
			){
				screenTextP[offTo] = c;
				screenDecosP[offTo].hiId = HILITE_VertSplit;
				screenDecosP[offTo].flags = getDecoFlags(HILITE_VertSplit);

				if (c >= 0x80) {
					 screenLinesUCG[offTo] = c;
					 screenLinesCG[MAX_COMBINED_SYMBOLS*offTo] = 0;
				} else
					 screenLinesUCG[offTo] = 0;
				charToScreen(offTo, row, col + coloff);
			}
		} else
			lineWrapsP[row] = false;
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
	if (p == NULL || *p == ZERO) {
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

//Output a single character directly to the screen and update screenTextP.
pub void
screen_putchar(int c, Unt row, Unt col, char decoFlags) {
	Byte buf[MB_MAXBYTES + 1];

	buf[mb_char2bytes(c, buf)] = ZERO;
	drawText(buf, row, col, decoFlags);
}

//Convert the character at screen position "off" to a sequence of bytes.
//Include the composing characters. "buf" must at least have the length MB_MAXBYTES + 1.
//Only to be used when screenLinesUCG[off] != 0. Return the produced number of bytes.
private int
utfc_char2bytes(int off, S buf) {
	int len = mb_char2bytes(screenLinesUCG[off], buf);
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (screenLinesCG[MAX_COMBINED_SYMBOLS*off + i] == 0)
			 break;
		len += mb_char2bytes(screenLinesCG[MAX_COMBINED_SYMBOLS*off + i], buf + len);
	}
	return len;
}


//Get a single character directly from screenTextP into "bytes", which must
//have a size of "MB_MAXBYTES + 1".
//If "deco" is not NULL, return the character's decoration flags into "*deco".
pub void
screen_getbytes(int row, int col, Byte* bytes, OUT Byte* decoFlags) {
	//safety check
	if (!screenTextP || row >= screenLinesRowsG || col >= screenLinesColsG)
		return;

	Unt off = lineStartsP[row] + col;
	if (decoFlags)
		*decoFlags = screenDecosP[off].flags;
	bytes[0] = screenTextP[off];
	bytes[1] = ZERO;

	if (screenLinesUCG[off] != 0)
		bytes[utfc_char2bytes(off, bytes)] = ZERO;
}

//Return true if composing characters for screen posn "off" differs from
//composing characters in "characterCombiner". Only to be used when screenLinesUCG[off] != 0.
private Boole
screen_comp_differs(int off, Unt* characterCombiner) {
	for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
		if (screenLinesCG[MAX_COMBINED_SYMBOLS*off + i] != (Unt)characterCombiner[i])
			return true;
		if (characterCombiner[i] == 0)
			break;
	}
	return false;
}

//Put string '*text' on the screen at position 'row' and 'col', with
//decorations 'deco', and update screenTextP[] and screenDecosP[].
//Note: only outputs within one row, message is truncated at screen boundary!
//Note: if screenTextP[], row and/or col is invalid, nothing is done.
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
	if (!screenTextP
			|| (int)row >= screenLinesRowsG || row == UNT
			|| (int)col >= screenLinesColsG || col < 0)
		return;
	Unt off = lineStartsP[row] + col;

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

		need_redraw = screenTextP[off] != c
			|| (mbyte_cells == 2 && screenTextP[off + 1] != 0)
			|| ((screenLinesUCG[off] != (Unt)(c < 0x80 && characterCombiner[0] == 0 ? 0 : u8c)
					|| (screenLinesUCG[off] != 0 && screen_comp_differs(off, characterCombiner)))
				)
			|| screenDecosP[off].flags != decoFlags;

		if ((need_redraw || force_redraw_this) && !skipForPopup(row, col)) {
			//The bold trick makes a single row of pixels appear in the next character. When a bold
			//character is removed, the next character should be redrawn too.  This happens for our own
			//GUI and for some xterms.
			if (need_redraw && screenTextP[off] != ' ' && ( term_is_xterm)) {
				if ((getDecoFlags(screenDecosP[off].hiId) & DECO_BOLD) != 0)
					force_redraw_next = true;
			}
			if (clear_next_cell)
				clear_next_cell = false;

			screenTextP[off] = c;
			screenDecosP[off].flags = decoFlags;
			screenDecosP[off].hiId = 0;
			screenColS[off] = -1;
			if (c < 0x80 && characterCombiner[0] == 0)
				screenLinesUCG[off] = 0;
			else {
				screenLinesUCG[off] = u8c;
				for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
					screenLinesCG[MAX_COMBINED_SYMBOLS*off + i] = characterCombiner[i];
					if (characterCombiner[i] == 0)
						break;
				}
			}
			if (mbyte_cells == 2) {
				screenTextP[off + 1] = 0;
				screenDecosP[off + 1].flags = decoFlags;
				screenDecosP[off + 1].hiId = 0;
				screenColS[off + 1] = -1;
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
			decoFlags = screenDecosP[off].flags;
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

//Put character screenTextP["off"] on the screen at position "row" and "col",
//using the decorations from screenDecosP["off"].
private void
charToScreen(Unt off, int row, int col) {
	//Check for illegal values, just in case (could happen just after resizing)
	if (row >= screenLinesRowsG || col >= screenLinesColsG)
		return;

	//Outputting a character in the last cell on the screen may scroll the screen up. Only do it
	//when the "xn" termcap property is set, otherwise mark the character invalid (update it when
	//scrolled up).
	if (*termCodesG[KS_XN] == ZERO && row == screenLinesRowsG - 1 && col == screenLinesColsG - 1) {
		screenDecosP[off].flags = 0;
		screenColS[off] = -1;
		return;
	}

	//Stop hiliting first, so it's easier to move the cursor.
	Short hiId;
	if (screen_charDeco != DECO_NONE)
		hiId = screen_charDeco;
	else
		hiId = screenDecosP[off].hiId;
	if (activeDecoP.hiId != hiId)
		drawStopHilite();

	drawMoveCursor(row, col);

	if (activeDecoP.hiId != hiId)
		startDrawingHilite(hiId);

	if (screenLinesUCG[off] != 0) {
		Byte buf[MB_MAXBYTES + 1];
		if (utf_ambiguous_width(screenLinesUCG[off])) {
			//not sure where the cursor is after drawing the ambiguous width character
			screenCursColG = 9999;
		} ei (mb_char2cells(screenLinesUCG[off]) > 1)
			++screenCursColG;

		//Convert the UTF-8 character to bytes and write it.
		buf[utfc_char2bytes(off, buf)] = ZERO;
		out_str(buf);
	} else {
		out_char(screenTextP[off]);
	}
	screenCursColG++;
}

//Draw a rectangle of the screen, inverted when "invert" is true.
//This uses the contents of screenTextP[] and doesn't change it.
pub void
screen_draw_rectangle(int row, int col, int height, int width, Boole invert) {
	if (!screenTextP)
		return;

	if (invert)
		screen_charDeco = DECO_INVERSE;
	for (int r = row; r < row + height; ++r) {
		int off = lineStartsP[r];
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
	screenTextP[off] = ' ';
	screenDecosP[off].flags = decoFlags;
	screenColS[off] = -1;
	screenLinesUCG[off] = 0;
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
	if (!screenTextP || start_row >= end_row || start_col >= end_col)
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

			off = lineStartsP[row] + col;
			end_off = lineStartsP[row] + end_col;

			//skip blanks (used often, keep it fast!)
			while (off < end_off && screenTextP[off] == ' '
					 && screenDecosP[off].flags == 0 && screenLinesUCG[off] == 0
			) {
				++off;
			}
			if (off < end_off) {         //something to be cleared
				col = off - lineStartsP[row];
				drawStopHilite();
				termMoveCursor(row, col); //clear rest of this screen line
				out_str(termCodesG[KS_CE]);
				drawResetCursorPosition();           //don't know where cursor is now
				col = end_col - col;
				while (col--) {           //clear chars in screenTextP
					space_to_screenline(off, 0);
					++off;
				}
			}
			did_delete = true;      //the chars are cleared now
		}

		off = lineStartsP[row] + start_col;
		c = c1;
		for (col = start_col; col < end_col; ++col) {
			if ((screenTextP[off] != c
				 || ((int)screenLinesUCG[off] != (c >= 0x80 ? c : 0))
				 || screenDecosP[off].flags != deco.flags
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
					if (screenTextP[off] != ' ' && (screenDecosP[off].flags & DECO_BOLD) != 0)
						force_next = true;
					else
						force_next = false;
				}
				screenTextP[off] = c;
				if (c >= 0x80) {
					screenLinesUCG[off] = c;
					screenLinesCG[MAX_COMBINED_SYMBOLS*off] = 0;
				} else
					screenLinesUCG[off] = 0;
				screenDecosP[off].flags = deco.flags;
				if (screenDecosP[off].hiId == HILITE_NULL) {
					screenDecosP[off] = deco;
				}
				if (!did_delete || c != ' ') {
					charToScreen(off, row, col);
				}
			}
			screenColS[off] = -1;
			++off;
			if (col == start_col) {
				if (did_delete)
					break;
				c = c2;
			 }
		}
		if (end_col == visibleColsG)
			lineWrapsP[row] = false;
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
	return (screenTextP != NULL);
}

//Resize the shell to visibleRowsG and visibleColsG.
//Allocate screenTextP[] and associated items.
//
//There may be some time between setting visibleRowsG and visibleColsG and (re)allocating
//screenTextP[]. This happens when starting up and when (manually) changing
//the shell size. Always use screenLinesRowsG and screenLinesColsG to access items
//in screenTextP[]. Use visibleRowsG and visibleColsG for positioning text etc. where the
//final size of the window is needed.
pub void
drawAllocScreen(Boole doclear) {
	static Boole entered = false;      //avoid recursiveness
	static Boole doneOutofmemMsg = false;   //did outofmem message

retry:
	//Allocation of the screen buffers is done only when the size changes and
	//when visibleRowsG and visibleColsG have been set and we have started doing full screen stuff.
	if ((screenTextP
			&& visibleRowsG == screenLinesRowsG
			&& visibleColsG == screenLinesColsG
			&& screenLinesUCG
		)
			|| visibleRowsG == 0
			|| visibleColsG == 0
			|| (!fullScreenG && !screenTextP)) {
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

	win_new_shellsize();    //fit the portals in the new sized shell

	computeColumnsForRulerAndCommand();      //recompute columns for shown command and ruler

	//We're changing the size of the screen.
	//- Allocate new arrays for screenTextP and screenDecosP.
	//- Move lines from the old arrays into the new arrays, clear extra
	//  lines (unless the screen is going to be cleared).
	//- Free the old arrays.
	//
	//If anything fails, make screenTextP NULL, so we don't do anything!
	//Continuing with the old screenTextP may result in a crash, because the size is wrong.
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
	//Clear screenColS to avoid a warning for uninitialized memory in jump_to_mouse().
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
		if (screenTextP || !doneOutofmemMsg) {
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
				if (old_row >= 0 && screenTextP) {
					int len = (screenLinesColsG < visibleColsG) ? screenLinesColsG : visibleColsG;

					//When switching to utf-8, don't copy characters, they may be invalid now.
					if (screenLinesUCG) {
						MEMMOVE(newScreenLines + newLineStarts[newRow],
						   screenTextP + lineStartsP[old_row], (Unt)len * sizeof(Byte)
						);
					}
					if (screenLinesUCG) {
						MEMMOVE(
						   new_screenLinesUCG + newLineStarts[newRow],
						   screenLinesUCG + lineStartsP[old_row],
						   (Unt)len * sizeof(Unt)
						);
						MEMMOVE(
						   new_screenLinesCG + MAX_COMBINED_SYMBOLS * newLineStarts[newRow],
						   screenLinesCG + MAX_COMBINED_SYMBOLS * lineStartsP[old_row],
						   (Unt)len * sizeof(Unt) * MAX_COMBINED_SYMBOLS
						);
					}
					MEMMOVE(
						newScreenDecos + newLineStarts[newRow],
						screenDecosP + lineStartsP[old_row], (Unt)len
					);
					MEMMOVE(
						newScreenCols + newLineStarts[newRow],
						screenDecosP + lineStartsP[old_row], (Unt)len * sizeof(ColNr)
					);
				}
			}
		}
		//Use the last line of the screen for the current line.
		currScreenLineS = newScreenLines + visibleRowsG * visibleColsG;
		memset(newPopupMask, 0, visibleRowsG * visibleColsG * sizeof(short));
		memset(newPopupTransparency, 0, visibleRowsG * visibleColsG * sizeof(char));
	}

	free_screenlines();

	//NOTE: this may result in all pointers nullifying.
	screenTextP = newScreenLines;
	screenLinesUCG = new_screenLinesUCG;
	screenLinesCG = new_screenLinesCG;
	screenDecosP = newScreenDecos;
	screenColS = newScreenCols;
	lineStartsP = newLineStarts;
	lineWrapsP = newLineWraps;
	tabIndsG = new_tabInds;
	popupMaskG = newPopupMask;
	popupMaskNextG = newPopupMaskNext;
	popupTransparencyG = newPopupTransparency;
	needRefreshPopupMaskG = true;

	//It's important that screenLinesRowsG and screenLinesColsG reflect the actual
	//size of screenTextP[].  Set them before calling anything.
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

pub void
free_screenlines(void) {
	EE_CLEAR(screenLinesUCG);
	EE_CLEAR(screenLinesCG);
	EE_CLEAR(screenTextP);
	EE_CLEAR(screenDecosP);
	EE_CLEAR(screenColS);
	EE_CLEAR(lineStartsP);
	EE_CLEAR(lineWrapsP);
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
	if (starting == NO_SCREEN || !screenTextP)
		return false;

	int did_clear = false;

	activeDecoP = defaultDecoP;   //force setting the None colors
	drawStopHilite();   //don't want hiliting here

	//blank out screenTextP
	for (int i = 0; i < visibleRowsG; ++i) {
		lineclear(lineStartsP[i], (int)visibleColsG, 0);
		lineWrapsP[i] = false;
	}

	if (doclear && can_clear(termCodesG[KS_CL])) {
		out_str(termCodesG[KS_CL]);      //clear the display
		did_clear = true;
		mustClearCommlineG = false;
		isModeDisplayedG = false;
	} else {
		//can't clear the screen, mark all chars with invalid decorations
		for (int i = 0; i < visibleRowsG; ++i)
			lineinvalid(lineStartsP[i], (int)visibleColsG);
		mustClearCommlineG = true;
	}

	isScreenClearedP = true;   //can use contents of screenTextP now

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

//Clear one line in screenTextP.
private void
lineclear(unsigned off, int width, Unt hiId) {
	(void)memset(screenTextP + off, ' ', (Unt)width * sizeof(Byte));
	(void)memset(screenLinesUCG + off, 0, (Unt)width * sizeof(Unt));
	(void)memset(screenDecosP + off, hiId, (Unt)width);
	(void)memset(screenColS + off, -1, (Unt)width * sizeof(ColNr));
}

//Mark one line in screenTextP invalid by setting the decorations to an invalid value.
private void
lineinvalid(Unt off, int width) {
	(void)memset(screenDecosP + off, -1, (Unt)width);
	(void)memset(screenColS + off, -1, (Unt)width * sizeof(ColNr));
}

//To be called when chars were sent to the terminal directly, outputting test on "screen_lnum".
pub void
drawLineWasClobbered(int screen_lnum) {
	lineinvalid(lineStartsP[screen_lnum], (int)visibleColsG);
}

//Copy part of a Screenline for vertically split portal "po".
private void
linecopy(int to, int from, Portal* po) {
	Unt offTo = lineStartsP[to] + po->windowCol;
	Unt offFrom = lineStartsP[from] + po->windowCol;

	MEMMOVE(screenTextP + offTo, screenTextP + offFrom, po->width * sizeof(Byte));

	MEMMOVE(screenLinesUCG + offTo, screenLinesUCG + offFrom, po->width * sizeof(Unt));
	MEMMOVE(
		screenLinesCG + MAX_COMBINED_SYMBOLS*offTo,
		screenLinesCG + MAX_COMBINED_SYMBOLS*offFrom,
		MAX_COMBINED_SYMBOLS * po->width * sizeof(Unt)
	);
	MEMMOVE( screenDecosP + offTo, screenDecosP + offFrom, po->width);
	MEMMOVE(screenColS + offTo, screenColS + offFrom, po->width * sizeof(ColNr));
}

//Return true if clearing with term string "p" would work.
//It can't work when the string is empty or it won't set the right background.
//Don't clear to end-of-line when there are popups, it may cause flicker.
pub int
can_clear(S p) {
	 return (*p != ZERO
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
	//Can't use screenTextP unless initialized
	if (!screenTextP)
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
			dec = screenDecosP + lineStartsP[row] + wouldbe_col;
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
				if (screenLinesUCG[lineStartsP[row] + i] != 0) {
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
					int off = lineStartsP[row] + screenCursColG;
					while (i-- > 0) {
						if (getDecoFlags(screenDecosP[off].hiId) != activeDecoP.flags)
						   drawStopHilite();
						out_char(screenTextP[off]);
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
	//Always do this in a vertically split portal. This will redraw from screenTextP[] when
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

//insert lines on the screen and update screenTextP[]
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
		  || redrawingForCallbackS > 0
		  || popup_visible
	)
		return FAIL;

	//There are seven ways to insert lines:
	//0. When in a vertically split portal and t_CV isn't set, redraw the
	//  characters from screenTextP[].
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
	//8. redraw the characters from screenTextP[].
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

	//Shift lineStartsP[] line_count down to reflect the inserted lines.
	//Clear the inserted lines in screenTextP[].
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
				lineclear(lineStartsP[j] + po->windowCol, po->width, clearHiId);
			else
				lineinvalid(lineStartsP[j] + po->windowCol, po->width);
			lineWrapsP[j] = false;
		} else {
			j = end - 1 - i;
			Unt temp = lineStartsP[j];
			while ((j -= line_count) >= row) {
				lineStartsP[j + line_count] = lineStartsP[j];
				lineWrapsP[j + line_count] = lineWrapsP[j];
			}
			lineStartsP[j + line_count] = temp;
			lineWrapsP[j + line_count] = false;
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

//Delete lines on the screen and update screenTextP[].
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
			 || redrawingForCallbackS > 0
	 )
		return FAIL;

	//Check if the rest of the current region will become empty.
	result_empty = row + line_count >= end;

	//We can delete lines only when 'db' flag not set or when 'ce' option available.
	can_delete = (*termCodesG[KS_DB] == ZERO || can_clear(termCodesG[KS_CE]));

	//There are six ways to delete lines:
	//0. When in a vertically split portal and t_CV isn't set, redraw the
	//  characters from screenTextP[].
	//1. Use termCodesG[KS_CD] if it exists and the result is empty.
	//2. Use newlines if row == 0 and count == 1 or termCodesG[KS_CDL] does not exist.
	//3. Use termCodesG[KS_CDL] (delete multiple lines) if it exists and line_count > 1 or
	//   none of the other ways work.
	//4. Use termCodesG[KS_CE] (erase line) if the result is empty.
	//5. Use termCodesG[KS_DL] (delete line) if it exists.
	//6. redraw the characters from screenTextP[].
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

	//Now shift lineStartsP[] line_count up to reflect the deleted lines.
	//Clear the inserted lines in screenTextP[].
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
				lineclear(lineStartsP[j] + po->windowCol, po->width, clearHiId);
			else
				lineinvalid(lineStartsP[j] + po->windowCol, po->width);
			lineWrapsP[j] = false;
		} else {
			//whole width, moving the line pointers is faster
			j = row + i;
			Unt temp = lineStartsP[j];
			while ((j += line_count) <= end - 1) {
				lineStartsP[j - line_count] = lineStartsP[j];
				lineWrapsP[j - line_count] = lineWrapsP[j];
			}
			lineStartsP[j - line_count] = temp;
			lineWrapsP[j - line_count] = false;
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
				 : (long)(po->cursor.lnum));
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
				|| VIsual_active);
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
				//These messages can get long, avoid a wrap in a narrow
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

				if (VIsual_active) {
					S p;
					//Don't concatenate separate words to avoid translation problems.
					switch ((VIsual_mode == Ctrl_V) * 2 + (VIsual_mode == 'V')) {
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
		if (reg_recording != 0 && editSubmodeMsgG == NULL) {  //otherwise it gets too long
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
	if (VIsual_active)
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
private int
get_encoded_char_adv(Byte **p) {
	Byte *s = *p;

	if (s[0] == '\\' && (s[1] == 'x' || s[1] == 'u' || s[1] == 'U')) {
		Long num = 0;
		int       bytes;
		int       n;

		for (bytes = s[1] == 'x' ? 1 : s[1] == 'u' ? 2 : 4; bytes > 0; --bytes) {
			*p += 2;
			n = hexhex2nr(*p);
			if (n < 0)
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
//portal-local value. "is_listchars" is true for "listchars" and false for "fillchars".
//When "apply" is false do not store the flags, only check for errors.
//Assume monocell characters. Return error message, NULL if it's OK.
pub S
set_chars_option(S newVal, Boole is_listchars, OUT ErrBuilder* errb){
	int       round, i, entries;
	S  p;
	S s;
	int c1 = 0, c2 = 0, c3 = 0;

	CharsTableEntry* tab;
	if (is_listchars) {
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
			if (is_listchars) {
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
		while (*p) {
			for (i = 0; i < entries; ++i) {
				if (!(STRNCMP(
						      p, tab[i].name.c, tab[i].name.len) == 0 && p[tab[i].name.len] == ':'
						)) {
					 continue;
				}

				s = p + tab[i].name.len + 1;

				c2 = c3 = 0;
				if (*s == ZERO) {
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
					if (*s == ZERO) {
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
						if (bookChar2Cells(c3) > 1)
						   return field_value_err(
						       OUT errb, e_wrong_character_width_for_field_str, tab[i].name.c
						   );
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
				}
				else {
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
//Commands that change text in the buffer must call changed_bytes() or doChangedLines() to mark the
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
//of stuff from Filemem to screenTextP[], and update curPor->bottomLine.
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
		doInvokeListenersOnChangedText(book);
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
					&& VIsual_active
					&& curPor->prevVisualEnd == curPor->cursor.lnum
					&& curPor->prevVisualMode == VIsual_mode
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

	drawAfterUpdatingScreen(true);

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
			n = this_ru_col - plen - 2;          //perform the calculation here so we only do it once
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

//To be called when "updatingScreenG" was set before and now the postponed side effects may happen
pub void
drawAfterUpdatingScreen(int) {
	 updatingScreenG = false;
	 term_check_channel_closed_recently();
}

//Update all portals into the current book.
pub void
drawUpdateCurBook(Unt type) {
	drawCurBookLater(type);
	drawUpdateScreen(type);
}

//Copy "text" to screenTextP using "deco". Returns the next screen column.
private int
text_to_screenline(Portal* po, S text, int col) {
	int off = (int)(currScreenLineS - screenTextP);

	Unt characterCombiner[MAX_COMBINED_SYMBOLS];
	int idx = off + col;

	//Store multibyte characters in screenTextP[] et al. correctly.
	for (S p = text; *p != ZERO; ) {
		int cells = mb_ptr2cells(p);
		int c_len = utfCharLen(p);
		if (col + cells > (int)po->width)
			break;
		screenTextP[idx] = *p;
		int u8c = utfc_ptr2char(p, characterCombiner);
		if (*p < 0x80 && characterCombiner[0] == 0) {
			screenLinesUCG[idx] = 0;
		} else {
			//Non-basic multilingual plane character: display as ? or fullwidth ?.
			screenLinesUCG[idx] = u8c;
			for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
				screenLinesCG[MAX_COMBINED_SYMBOLS*idx + i] = characterCombiner[i];
				if (characterCombiner[i] == 0)
					 break;
			}
		}
		if (cells > 1)
			screenTextP[idx + 1] = 0;
		col += cells;
		idx += cells;
		p += c_len;
	}
	return col;
}

//Copy "buf[len]" to screenTextP["off"] and set decoration flags to "flags".
private void
copyTextWithDecos(int off, S buf, int len, char flags) {
	MEMMOVE(screenTextP + off, buf, (Unt)len);
	memset(screenLinesUCG + off, 0, sizeof(Unt) * (Unt)len);
	for (int i = 0; i < len; ++i)
		screenDecosP[off + i].flags = flags;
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
	int off = (int)(currScreenLineS - screenTextP);

	//Build the fold line:
	//1. Add the commPortTypeG for the command-line portal
	//2. Add the 'number' or 'relativenumber' column
	//3. Compose the text
	//4. Add the text
	//5. set hiliting for the Visual area an other text
	int col = 0;

	//1. Add the commPortTypeG for the command-line portal
	if (po == commPortPortG) {
		screenTextP[off] = commPortTypeG;
		screenDecosP[off].flags = getDecoFlags(HILITE_None);
		screenLinesUCG[off] = 0;
		++col;
	}

# define RL_MEMSET(p, v, l) \
	do { \
	for (int ri = 0; ri < l; ++ri) \
		 screenDecosP[off + (p) + ri].flags = v; \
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
			 //'number' + 'relativenumber': cursor line shows absolute
			 //line number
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

	//5. move the text to currScreenLineS.  Fill up with "fold" from @fillchars.
	//   Right-left text is put in columns 0 - number-col, normal text is put
	//   in columns number-col - portal-width.
	col = text_to_screenline(po, text, col);

	//Fill the rest of the line with the fold filler
	while (col < (int)po->width) {
		int c = fillCharsG.fold;
		if (c >= 0x80) {
			screenLinesUCG[off + col] = c;
			screenLinesCG[MAX_COMBINED_SYMBOLS*(off + col)] = 0;
			screenTextP[off + col] = 0x80; //avoid storing zero
		} else {
			screenLinesUCG[off + col] = 0;
			screenTextP[off + col] = c;
		}
		col++;
	}

	if (text != buf)
		eeglFree(text);

	//6. set hiliting for the Visual area an other text.
	//If all folded lines are in the Visual area, hilite the line.
	if (VIsual_active && po->book == curPor->book) {
		if (LTOREQ_POS(curPor->cursor, VIsual)) {
			//Visual is after curPor->cursor
			top = &curPor->cursor;
			bot = &VIsual;
		} else {
			//Visual is before curPor->cursor
			top = &VIsual;
			bot = &curPor->cursor;
		}
		if (lnum >= top->lnum
			&& lnume <= bot->lnum
			&& (VIsual_mode != 'v'
				 || ((lnum > top->lnum || (lnum == top->lnum && top->col == 0))
						&& (lnume < bot->lnum
						    || (lnume == bot->lnum && (bot->col) >= memGetBookLen(po->book, lnume))))
				)
		) {
			if (VIsual_mode == Ctrl_V) {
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

	drawFlushLine(row + po->windowRow, po->windowCol, po->width, po->width, -1, 0);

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
			//Otherwise, display normally (can be several display lines when 'wrap' is on).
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
				//we may need the size of that too long line later on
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
	long j;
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
	if ((VIsual_active && book == curPor->book)
		 || (po->prevVisualEnd != 0 && type != UPD_NOT_VALID)
	) {
		LineNr from, to;

		if (VIsual_active) {
			if (VIsual_mode != po->prevVisualMode || type == UPD_INVERTED_ALL) {
				//If the type of Visual selection changed, redraw the whole
				//selection. Also when the ownership of the X selection is gained or lost.
				if (curPor->cursor.lnum < VIsual.lnum) {
					from = curPor->cursor.lnum;
					to = VIsual.lnum;
				} else {
					from = VIsual.lnum;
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

				if (VIsual.lnum != po->oldVisualLnum || VIsual.col != po->oldVisualCol) {
					if (po->oldVisualLnum < from && po->oldVisualLnum != 0)
						from = po->oldVisualLnum;
					if (po->oldVisualLnum > to)
						to = po->oldVisualLnum;
					if (VIsual.lnum < from)
						from = VIsual.lnum;
					if (VIsual.lnum > to)
						to = VIsual.lnum;
				}
			}

			//If in block mode and changed column or curPor->cursWant: update all lines.
			//First compute the actual start and end column.
			if (VIsual_mode == Ctrl_V) {
				ColNr fromc, toc;
				bookGetLeftRightVcols(po, &VIsual, &curPor->cursor, OUT &fromc, OUT &toc);
				++toc;
				if (curPor->cursWant == MAXCOL) {
					int cursor_above = curPor->cursor.lnum < VIsual.lnum;

					//Need to find the longest line.
					toc = 0;
					Pos pos;
					pos.coladd = 0;
					for (pos.lnum = curPor->cursor.lnum;
						  cursor_above ? pos.lnum <= VIsual.lnum : pos.lnum >= VIsual.lnum;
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
					if (from > VIsual.lnum)
						from = VIsual.lnum;
					if (to < VIsual.lnum)
						to = VIsual.lnum;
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

	if (VIsual_active && book == curPor->book) {
		po->prevVisualMode = VIsual_mode;
		po->prevVisualEnd = curPor->cursor.lnum;
		po->oldVisualLnum = VIsual.lnum;
		po->oldVisualCol = VIsual.col;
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
	++redrawingForCallbackS;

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

	--redrawingForCallbackS;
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
	m->c_extra = '|';
	m->c_final = ZERO;
	if (useCursorLineHilite(po, m->lnum))
		m->charDeco = getFullDecoration(HILITE_CurrentSign);
	else
		m->charDeco = getFullDecoration(HILITE_SignColumn);
	m->extraBytes.len = 1;
	//TODO implement signs
}

//Draw the relative line number and, if present, the sign. Draw to m->extra
private void
drawLineNumber(OUT DrawCtx* m, Portal* po) {
	int lnum_row = m->startrow + m->filler_lines + m->textPropAbove_count;

	//Draw the line number (empty space after wrapping).
	//When there are text properties above the line, put the line number below them.
	if (m->row == lnum_row){
		Long num = labs((Long)visibleLineDistanceFromCursor(po, m->lnum));
		if (num > 99)
			num = 99; //should be unreachable - who has a monitor with over 99 text lines?
		Unt bTens = num/10;
		Unt bOnes = (num - 10*bTens);

		m->extra[0] = bTens > 0 ? '0' + bTens : ' ';
		m->extra[1] = '0' + bOnes;
		m->extra[2] = ZERO;

		m->extraBytes.c = m->extra;
		m->c_extra = ZERO;
		m->c_final = ZERO;
	} else {
		//If the line takes more than 1 screen row, fill extra rows with blanks
		m->c_extra = ' ';
		m->c_final = ZERO;
	}
	m->extraBytes.len = 2;
	m->charDeco = getFullDecoration(HILITE_LineNr);
	//When @cursor.line is set, hilite the line number of the current line differently.
	//When @cursorlineopt does not have "line" only hilite the line number itself.
	//TODO: Can we use CursorLine instead of CursorLineNr when CursorLineNr isn't set?
	if (po->o.cursorLine
			&& m->lnum == po->cursor.lnum
			&& (m->row == lnum_row || (m->row > lnum_row))
	)
		m->charDeco = getFullDecoration(HILITE_CurrentLineNr);
	if (m->lnum < po->cursor.lnum && getDecoFlags(HILITE_LineNrAbove) != 0)
		//Use LineNrAbove
		m->charDeco = getFullDecoration(HILITE_LineNrAbove);
	ei (m->lnum > po->cursor.lnum && getDecoFlags(HILITE_LineNrBelow) != 0)
		//Use LineNrBelow
		m->charDeco = getFullDecoration(HILITE_LineNrBelow);
	lo("line nr fg %d bg %d presense %d",
			m->charDeco.fg, m->charDeco.bg, m->charDeco.fieldPresence);
}

private void
showbreakAndFiller(Portal* po, DrawCtx* m) {
	if (m->filler_todo > 0) {
		//Draw "deleted" diff line(s).
		if (bookChar2Cells(fillCharsG.diff) > 1) {
			m->c_extra = '-';
			m->c_final = ZERO;
		} else {
			m->c_extra = fillCharsG.diff;
			m->c_final = ZERO;
		}
		m->extraBytes.len = po->width - m->col;
		m->charDeco = getFullDecoration(HILITE_DiffDeleted);
	}
}

//Return the cell size of virtual text after truncation.
private int
textprop_size_after_trunc(
	Portal* po,
	int padding,
	OUT Text* extra
) {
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

//Call drawFlushLine() using values from "m". Also takes care of putting "<<<" on the first line
//for @smoothscroll. When "clear_end" is true, clear until the end of
//the screen line.
private void
smoothFlushScreenLine(Portal* po, DrawCtx* m, Boole clear_end) {
	if (m->row == 0 && po->skipCol > 0) {
		int off = (int)(currScreenLineS - screenTextP);
		int skip = 0;

		//Do not overwrite the line number, change "123 text" to "123<<<xt"
		while (skip < (int)po->width && ISDIGIT(screenTextP[off])) {
			++off;
			++skip;
		}

		for (int i = 0; i < 3 && i + skip < (int)po->width; ++i) {
			screenTextP[off] = '<';
			screenLinesUCG[off] = 0;
			screenDecosP[off].flags = getFullDecoration(HILITE_None).flags;
			++off;
		}
	}

	drawFlushLine(
		m->screen_row, po->windowCol, m->col, clear_end ? po->width : -po->width,
		m->vcol - 1, m->flushFlags
	);
}

//Called when finished with the line: draw the screen line and handle any hiliting until the
//right of the portal.
private void
finalizeDrawingLineOnScreen(Portal* po, DrawCtx* m) {
	Long v = (m->startrow == 0 ? po->skipCol : 0);
	int wcol = m->col;
	//check if line ends before left margin
	if (m->vcol < v + wcol - normalPortalColumnOffset(po))
		m->vcol = v + wcol - normalPortalColumnOffset(po);
#define VCOL_HLC (m->vcol - m->virtualOffset)

	if (m->lineDeco.hiId != HILITE_NULL || m->portalDeco.flags != 0) {
		int rightmost_vcol = 0;

		while ((m->col < (int)po->width)) {
			screenTextP[m->off] = ' ';
			screenLinesUCG[m->off] = 0;

			Decoration deco = (m->lineDeco.hiId != HILITE_NULL) ? m->portalDeco : m->lineDeco;
			screenDecosP[m->off].flags = deco.flags;
			screenColS[m->off] = m->vcol;
			++m->off;
			++m->col;
			++m->vcol;

			if (VCOL_HLC > rightmost_vcol && m->lineDeco.flags == 0 && m->portalDeco.flags == 0)
				break;
		}
	}

	//Set increasing virtual columns in screenColS[] to set correct curswant
	//(or "coladd" for 'virtualedit') when clicking after end of line.
	m->flushFlags |= SLF_INC_VCOL;
	smoothFlushScreenLine(po, m, true);
	m->flushFlags &= ~SLF_INC_VCOL;
	++m->row;
	++m->screen_row;
}
#undef VCOL_HLC

//Start a screen line at column zero.
//When "save_extra" is true, save and reset extraBytes, etc.
private void
drawLineOnScreen_start(OUT DrawCtx* m, Boole save_extra) {
	m->col = 0;
	m->off = (Unt)(currScreenLineS - screenTextP);
	m->needLinebreak = false;

	if (save_extra) {
		//reset the drawing state for the start of a wrapped line
		m->state = DRAWING_START;
		m->savedExtra = m->extraBytes;
		m->saved_extraDeco = m->extraDeco;
		m->saved_extra_for_textprop = m->textPropHasExtra;
		m->saved_c_extra = m->c_extra;
		m->saved_c_final = m->c_final;
		m->needLinebreak = true;
		m->saved_charDeco = m->charDeco;

		//these are not used until restored in drawLineOnScreen_continue()
		m->extraBytes.len = 0;
	}
}

//Called when m->state is set to DRAWING_TEXT.
private void
drawLineOnScreen_continue(DrawCtx* m) {
	if (m->saved_n_extra > 0) {
		//Continue item from end of wrapped line.
		m->saved_n_extra = 0;
		m->c_extra = m->saved_c_extra;
		m->c_final = m->saved_c_final;
		m->extraBytes = m->savedExtra;
		m->extraDeco = m->saved_extraDeco;
		m->textPropHasExtra = m->saved_extra_for_textprop;
		m->charDeco = m->saved_charDeco;
	} else
		m->charDeco = m->portalDeco;
}

private void
applyCursorlineHilite(DrawCtx* m) {
	overlayDeco(OUT &m->lineDeco, OVERLAY_DECO_ALTERED_BG);
}

#define VCOL_HLC (m->vcol - m->virtualOffset)

//Actual text of the line. Return false if need to break from the loop in drawLineLoop
private Boole
drawLineContent(
		DrawCtx* m, Portal* port, Subcontext* c, SubSubcontext* sc, Unt currSymb
) {
	int charsWithOverrulingUnder = 0;       //chars with overruling special deco
	Decoration charDecoSavedForOverruling;

	//At end of the text line or just after the last character.
	if ((m->didLine || sc->didLineDeco == 1) && m->eol_hl_off == 0) {
		//flag to indicate whether prevcol equals startcol of search_hl or one of the matches
		int prevcol_hl_flag = get_prevcol_hl_flag(
			 port, &screenSearchP, (long)(m->ptr - m->line) - (currSymb == ZERO)
		);
		//Invert at least one char, used for Visual and empty line or hilite match at end of
		//line. If it's beyond the last char on the screen, just overwrite that one (tricky!)  Not
		//needed when a '$' was displayed for 'list'.
		if (listCharsG.eol == sc->listCharEndOfLine
			 && ((sc->areaDeco.hiId != HILITE_NULL && m->vcol == m->fromcol
						 && (VIsual_mode != Ctrl_V
						      || c->lnum == VIsual.lnum
						      || c->lnum == curPor->cursor.lnum)
						 && currSymb == ZERO
				  )
				  //hilite @hlsearch match at end of line
				  || (prevcol_hl_flag
						&& !(port->o.cursorLine && c->lnum == port->cursor.lnum
							&& !(port == curPor && VIsual_active))
						&& m->diff_hlf == 0
						&& sc->didLineDeco <= 1
					  )
				)
		) {
			int n = 0;

			if (m->col >= (int)port->width)
				n = -1;
			if (n != 0) {
				//At the portal boundary, hilite the last character instead (better than nothing)
				m->off += n;
				m->col += n;
			} else {
				//Add a blank character to hilite.
				screenTextP[m->off] = ' ';
				screenLinesUCG[m->off] = 0;
			}
			if (sc->areaDeco.hiId == HILITE_NULL) {
				//Use decos from the match with highest priority among 'search_hl' and the match list
				HiliteId charHiId;
				get_search_match_hl(port, &screenSearchP, (long)(m->ptr - m->line), &charHiId);
				m->charDeco = getFullDecoration(charHiId);
			}
			screenDecosP[m->off] = m->charDeco;
			screenColS[m->off] = m->vcol;
			++m->col;
			++m->off;
			++m->vcol;
			m->eol_hl_off = 1;
		}
	}

	//At end of the text line.
	if (m->didLine) {
		finalizeDrawingLineOnScreen(port, m);

		//Update cursorLineHeight and isCursorLineFolded if the cursor line
		//was updated (saves a call to plines() later).
		if (c->inCurLine) {
			curPor->cursorLineRow = m->startrow;
			curPor->cursorLineHeight = m->row - m->startrow;
			curPor->isCursorLineFolded = false;
			curPor->cacheState |= (VALID_CHEIGHT|VALID_CROW);
		}
		return false;
	}

	Decoration vcolDecoSaved = EMPTY_DECO;

	if (m->state == DRAWING_TEXT)
		sc->vcol_prev = m->vcol;

	//Store character to be displayed.
	if (m->state < DRAWING_TEXT || m->cellsToSkip <= 0) {
		//Store the character.
		screenTextP[m->off] = currSymb;
		if (sc->mb_utf8) {
			screenLinesUCG[m->off] = sc->multiByte;
			if ((currSymb & 0xff) == 0)
				screenTextP[m->off] = 0x80;   //avoid storing zero
			for (Unt i = 0; i < MAX_COMBINED_SYMBOLS; ++i) {
				screenLinesCG[MAX_COMBINED_SYMBOLS * m->off + i] = sc->characterCombiner[i];
				if (sc->characterCombiner[i] == 0)
					return false;
			}
		} else
			screenLinesUCG[m->off] = 0;

		if (sc->multiDeco.hiId < HILITE_NULL) {
			screenDecosP[m->off].flags = sc->multiDeco.flags;
			sc->multiDeco = EMPTY_DECO;
		} else
			screenDecosP[m->off].flags = m->charDeco.flags;

		if (m->state > DRAWING_NR && m->filler_todo <= 0)
			screenColS[m->off] = m->vcol;
		else
			screenColS[m->off] = -1;

		if (mb_char2cells(sc->multiByte) > 1) {
			//Need to fill two screen columns.
			++m->off;
			++m->col;
			//UTF-8: Put a 0 in the second screen char.
			screenTextP[m->off] = 0;

			if (m->state > DRAWING_NR && m->filler_todo <= 0)
				screenColS[m->off] = ++m->vcol;
			else
				screenColS[m->off] = -1;

			//When "m->tocol" is halfway a character, set it to the end
			//of the character, otherwise hiliting won't stop.
			if (m->tocol == m->vcol)
				++m->tocol;

		}
		++m->off;
		++m->col;
	} else
		m->cellsToSkip--;

	if (m->state > DRAWING_NR && sc->skippedCells > 0) {
		m->vcol += sc->skippedCells;
		sc->skippedCells = 0;
	}

	//Only advance the "m->vcol" when after the relative line number column
	if (m->state > DRAWING_NR && m->filler_todo <= 0)
		++m->vcol;

	if (vcolDecoSaved.hiId < HILITE_NULL)
		m->charDeco = vcolDecoSaved;

	//restore decorations after "precedes" in @listchars
	if (m->state > DRAWING_NR && charsWithOverrulingUnder == 1)
		m->charDeco = charDecoSavedForOverruling;
	charsWithOverrulingUnder--;

	//restore decorations after last @listchars char
	if (sc->numDecoCells > 0 && m->state == DRAWING_TEXT && --(sc->numDecoCells) == 0)
		m->charDeco = sc->charDecoSaved;

	//At end of screen line and there is more to come: Display the line
	//so far. If there is no more to display it is caught above.
	if ((m->col >= (int)port->width)
			&& (m->state != DRAWING_TEXT
			 || *m->ptr != ZERO
			 || m->filler_todo > 0
			 || sc->textPropAbove
			 || m->textPropNext <= c->lastTextpropTextInd
			 || (port->o.list && listCharsG.eol != ZERO && sc->listCharEndOfLine != UNT)
			 || (m->extraBytes.len != 0 && (m->c_extra != ZERO || m->extraBytes.c[0] != ZERO)))
	){
		smoothFlushScreenLine(port, m, true);
		++m->row;
		++m->screen_row;

		//When the portal is too narrow, draw all "@" lines.
		if (m->state != DRAWING_TEXT && m->filler_todo <= 0) {
			drawVoidAtPortalEnd(port, '@', ' ', true, m->row, port->height, HILITE_None);
			drawVerticalSeparator(port, m->row);
			m->row = m->endRow;
		}

		//When line got too long for screen, break here.
		if (m->row == m->endRow) {
			++m->row;
			return false;
		}

		if (screenCursRowG == m->screen_row - 1
			  && m->filler_todo <= 0
			  && !sc->textPropAbove
			  && port->width == visibleColsG
		) {
			//Remember that the line wraps, used for modeless copy.
			lineWrapsP[m->screen_row - 1] = true;

			//Special trick to make copy/paste of wrapped lines work with xterm/screen: write an
			//extra character beyond the end of the line. This will work with all terminal types
			//(regardless of the xn,am settings).
			//Only do this if the cursor is on the current line (something has been written in it).
			//Don't do this for a portal not at the right screen border.
			//First make sure we are at the end of the screen line, then output the same
			//character again to let the terminal know about the wrap.  If the terminal doesn't
			//auto-wrap, we overwrite the character.
			if (screenCursColG != (int)port->width) {
				charToScreen(
					lineStartsP[m->screen_row - 1] + (Unt)topframeG->width - 1,
					m->screen_row - 1,
					(int)(topframeG->width - 1)
				);
			}

			out_char(screenTextP[lineStartsP[m->screen_row - 1] + (topframeG->width - 1)]);

			//force a redraw of the first char on the next line
			screenDecosP[lineStartsP[m->screen_row]].hiId = 0;
			drawResetCursorPosition();   //don't know where cursor is now
		}

		drawLineOnScreen_start(m, true);

		--m->filler_todo;
		//When the filler lines are actually below the last line of the
		//file, don't draw the line itself, break here.
		if (m->filler_todo == 0 && port->bottFill)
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
	if (m->diff_hlf == HILITE_None
			&& m->ptr - m->line >= *c->changeStart
			&& m->extraBytes.len == 0
	)
		m->diff_hlf = added
			? HILITE_DiffAddedTextInChanged : HILITE_DiffChangedTextInChanged;
	if ((m->diff_hlf == HILITE_DiffChangedTextInChanged
				|| m->diff_hlf == HILITE_DiffAddedTextInChanged)
			&& ((m->ptr - m->line >= *c->changeEnd && m->extraBytes.len == 0)
					 || (m->extraBytes.len > 0 && m->textPropHasExtra))
	)
		m->diff_hlf = HILITE_None;      //changed line
	m->lineDeco = getFullDecoration(m->diff_hlf);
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
				m->c_extra = ZERO;
				m->c_final = ZERO;
				m->textPropHasExtra = true;
				m->start_extra_for_textprop = true;
				m->extraDeco = usedDeco;
				sc->numDecoCells = mb_charlen(p);
				*textPropDeco = EMPTY_DECO;
				*textPropDeco_comb = EMPTY_DECO;
				if (*m->ptr == ZERO)
					//don't combine char deco after EOL
					sc->textPropFlags &= ~PT_FLAG_COMBINE;
				if (port->width > 2) {

					//Take care of padding, right-align and truncation.
					//Shared with win_lbr_chartabsize(), must do exactly the same.
					int start_line = text_prop_position(
						port, t, OUT &(m->extraBytes),
						OUT &sc->numDecoCells
					);

					m->virtualOffset += eeglStrSize(m->extraBytes.c);

					//When @wrap is off, for "below" we need to start a new line explicitly
					if (start_line) {
						finalizeDrawingLineOnScreen(port, m);

						//When line got too long for screen, break here.
						if (m->row == m->endRow) {
							m->row++;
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
	if (m->c_extra != ZERO || (m->extraBytes.len == 1 && m->c_final != ZERO)) {
		currSymb = (m->extraBytes.len == 1 && m->c_final != ZERO)
			? m->c_final : m->c_extra;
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
		if ((m->col >= (int)port->width - 1) && mb_char2cells(sc->multiByte) == 2) {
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
		if (m->saved_n_extra <= 0) {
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
		m->c_extra = ZERO;
		m->c_final = ZERO;
		if (sc->areaDeco.hiId == HILITE_NULL && m->searchHiId == 0) {
			sc->numDecoCells = m->extraBytes.len + 1;
			m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
			sc->charDecoSaved = m->charDeco; //save current deco
		}
	} ei (multibLength == 0)  //at the ZERO at end-of-line
		multibLength = 1;

	//If a double-width char doesn't fit display a '>' in the
	//last column; the character is displayed at the start of the next line.
	if (( (m->col >= (int)port->width - 1)) && mb_char2cells(sc->multiByte) == 2) {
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
		m->c_extra = MB_FILLER_CHAR;
		m->c_final = ZERO;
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
		m->bufferLen = (long)(m->ptr - m->line);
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
		//turn it into something else on the way to putting it into "screenTextP".
		if (currSymb == TAB && (!port->o.list || listCharsG.tab1)) {
			int tab_len = 0;
			Long vcol_adjusted = m->vcol; //removed showbreak len

			//tab amount depends on current column
			tab_len = (int)port->book->o.shiftWidth - vcol_adjusted
				% (int)port->book->o.shiftWidth - 1;

			m->extraBytes.len = tab_len;
			sc->mb_utf8 = false;   //don't draw as UTF-8
			if (port->o.list) {
				currSymb = (m->extraBytes.len == 0 && listCharsG.tab3)
						      ? listCharsG.tab3
						      : listCharsG.tab1;
				m->c_extra = listCharsG.tab2;
				m->c_final = listCharsG.tab3;
				sc->numDecoCells = tab_len + 1;
				m->extraDeco = getFullDecoration(HILITE_MetaSpecialKeys);
				sc->multiByte = currSymb;
				if (mb_char2len(currSymb) > 1) {
					sc->mb_utf8 = true;
					sc->characterCombiner[0] = 0;
					currSymb = 0xc0;
				}
			} else {
				m->c_final = ZERO;
				m->c_extra = ' ';
				currSymb = ' ';
			}
		} ei (currSymb == ZERO
			&& m->extraBytes.len == 0
			&& (port->o.list
				 || ((m->fromcol >= 0 || c->fromcol_prev >= 0)
						&& m->tocol > m->vcol
						&& VIsual_mode != Ctrl_V
						&& (m->col < (int)port->width)
						&& !(c->noInvertCursor
							&& c->lnum == port->cursor.lnum
							&& (ColNr)m->vcol == port->virtCol)
					 )
				)
			&& sc->listCharEndOfLine != UNT
		){
			//Display a '$' after the line or hilite an extra character if the line break is
			//included. For a diff line the hiliting continues after the "$".
			if (m->diff_hlf == 0 && m->lineDeco.hiId == HILITE_NULL) {
				//In virtualedit, visual selections may extend beyond end of line.
				if ((c->areaHiliting && virtual_active()
						    && m->tocol != MAXCOL
						    && m->vcol < m->tocol)
				) {
					m->extraBytes.len = 0;
				} else {
					m->extraBytes = tConst(u8"");
					m->c_extra = ZERO;
					m->c_final = ZERO;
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
			m->c_extra = ZERO;
			m->c_final = ZERO;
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
		} ei (VIsual_active
			 && (VIsual_mode == Ctrl_V || VIsual_mode == 'v')
			 && virtual_active()
			 && m->tocol != MAXCOL
			 && m->vcol < m->tocol
			 && ( (m->col < (int)port->width))
		){
			currSymb = ' ';
			m->ptr--;       //put it back at the ZERO
		} ei ((  m->diff_hlf != HILITE_NULL
				|| m->portalDeco.hiId != HILITE_NULL
				|| m->lineDeco.hiId != HILITE_NULL
			) && (m->col < (int)port->width)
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
			if (m->diff_hlf == HILITE_DiffChangedTextInChanged
					|| m->diff_hlf == HILITE_DiffAddedTextInChanged
			) {
				m->diff_hlf = HILITE_None;
				if (c->visualDeco.hiId == HILITE_NULL || !decoEq(m->charDeco, c->visualDeco)) {
					m->charDeco = getFullDecoration(m->diff_hlf);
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
	sc.vcol_prev = -1;      //"m.vcol" of previous character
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
					m->c_extra = commPortTypeG;
					m->c_final = ZERO;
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
				if ((m->row + 1 - m->startrow < c->drawingOnlyNumberCol
						&& (   getFullDecoration(HILITE_LineNrAbove).flags != 0
						    || getFullDecoration(HILITE_LineNrBelow).flags != 0
						   )
					)
					|| m->filler_todo > 0
				) {
					++m->row;
					++m->screen_row;
					if (m->row == m->endRow)
						break;
					--m->filler_todo;
					if (m->filler_todo == 0 && port->bottFill)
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
			if (m->vcol == m->fromcol
					 || (m->vcol + 1 == m->fromcol
						   && ((m->extraBytes.len == 0 && mb_ptr2cells(m->ptr) > 1)
						       || (m->extraBytes.len > 0 && mb_ptr2cells(m->extraBytes.c) > 1)
						      )
						 )
					 || ((int)sc.vcol_prev == c->fromcol_prev
						   && sc.vcol_prev < m->vcol //not at margin
						   && m->vcol < m->tocol)
			)
				*areaDecoTmp = c->visualDeco;      //start hiliting
			ei (areaDecoTmp->hiId != HILITE_NULL
				  && (m->vcol == m->tocol || (c->noInvertCursor && (ColNr)m->vcol == port->virtCol))
			)
				areaDecoTmp->hiId = HILITE_NULL;      //stop hiliting

			if (m->extraBytes.len == 0) {
				//Check for start/end of 'hlsearch' and other matches. After end, check for
				//start/end of next match. When another match, have to check for start again.
				m->bufferLen = (long)(m->ptr - m->line);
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

			if (m->diff_hlf != 0) {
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
				 && ((m->fromcol == -10 && m->tocol == MAXCOL)
						|| m->vcol < m->fromcol
						|| sc.vcol_prev < c->fromcol_prev
						|| m->vcol >= m->tocol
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
		//When all characters are the same, c_extra is used. If m->c_final is set, it will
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
	c.fromcol_prev = -2;   //start of inverting after cursor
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

	m.lnum = lnum;
	m.startrow = startScreenRow;
	m.endRow = endrow;
	m.row = startScreenRow;
	m.screen_row = m.row + port->windowRow;
	m.fromcol = -10;
	m.tocol = MAXCOL;

	if (drawingOnlyNumberCol == 0) { //normal line, with content
		//handle Visual active in this portal
		if (VIsual_active && port->book == curPor->book) {
			Pos* top;
			Pos* bot;
			if (LTOREQ_POS(curPor->cursor, VIsual)) {
				//Visual is after curPor->cursor
				top = &curPor->cursor;
				bot = &VIsual;
			} else {
				//Visual is before curPor->cursor
				top = &VIsual;
				bot = &curPor->cursor;
			}

			c.isLineVisible = (lnum >= top->lnum && lnum <= bot->lnum);
			if (VIsual_mode == Ctrl_V) {
				//block mode
				if (c.isLineVisible) {
					m.fromcol = port->oldCursorFcol;
					m.tocol = port->oldCursorLcol;
				}
			} else {
				//non-block mode
				if (lnum > top->lnum && lnum <= bot->lnum)
					m.fromcol = 0;
				ei (lnum == top->lnum) {
					if (VIsual_mode == 'V')   //linewise
						m.fromcol = 0;
					else {
						bookGetVirtualColInVirtualMode(port, top, (ColNr *)&m.fromcol, NULL, NULL);
						if (gchar_pos(top) == ZERO)
						   m.tocol = m.fromcol + 1;
					}
				}
				if (VIsual_mode != 'V' && lnum == bot->lnum) {
					if (bot->col == MAXCOL)
						m.tocol = MAXCOL;
					else {
						pos = *bot;
						bookGetVirtualColInVirtualMode(port, &pos, NULL, NULL, (ColNr *)&m.tocol);
						++m.tocol;
					}
				}
			}

			//Check if the character under the cursor should not be inverted
			if (!highlight_match && c.inCurLine)
				c.noInvertCursor = true;

			//if inverting in this line set areaHiliting
			if (m.fromcol >= 0) {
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
				getvcol(curPor, &(curPor->cursor), (ColNr *)&m.fromcol, NULL, NULL);
			else
				m.fromcol = 0;
			if (lnum == curPor->cursor.lnum + search_match_lines) {
				pos.lnum = lnum;
				pos.col = search_match_endcol;
				getvcol(curPor, &pos, (ColNr *)&m.tocol, NULL, NULL);
			} else
				m.tocol = MAXCOL;
			//do at least one character; happens when past end of line
			if (m.fromcol == m.tocol && search_match_endcol)
				m.tocol = m.fromcol + 1;
			c.areaHiliting = true;
			overlayDeco(OUT &c.visualDeco, OVERLAY_DECO_INVERT);
		}
	}

	LineDiffStatus linestatus;
	m.filler_lines = diff_check_with_linestatus(port, lnum, OUT &linestatus);

	DiffLine lineChanges;
	CLEAR_FIELD(lineChanges);

	//Changed lines hilitin'
	if (linestatus != LINE_STATUS_UNCHANGED) {
		if (linestatus == LINE_STATUS_CHANGED) {
			if (diff_find_change(port, lnum, &lineChanges)) {
				m.diff_hlf = HILITE_DiffTextAdd;   //added line
			} ei (lineChanges.num_changes > 0) {
				int added = diff_change_parse(
					&lineChanges, &lineChanges.changes[0], &changeStart, &changeEnd
				);
				if (changeStart == 0) {
					if (added)
						m.diff_hlf = HILITE_DiffAddedTextInChanged;
					else
						m.diff_hlf = HILITE_DiffChangedTextInChanged;
				} else
					m.diff_hlf = HILITE_None; //unchanged text on changed line
				m.changeIndex = 0;
			} else {
				m.diff_hlf = HILITE_None;   //changed line
				m.changeIndex = 0;
			}
		} else
			m.diff_hlf = HILITE_DiffTextAdd;

		c.areaHiliting = true;
	}

	if (lnum == port->topLine)
		m.filler_lines = port->topFill;

	m.filler_todo = m.filler_lines;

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

		//Text props "above" move the line number down to where the text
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
		m.row += m.textPropAbove_count;
		if (m.row >= m.endRow) {
			eeglFree(c.textProps);
			eeglFree(c.textPropIndices);
			return m.row;
		}
		m.screen_row += m.textPropAbove_count;
	}

	c.vcolFirstChar = 0;

	//If a single line that doesn't fit: Advance to the first character to be displayed.
	m.bufferLen = startScreenRow == 0 ? port->skipCol - skippedVirtualLen : 0;
	if (m.bufferLen > 0 && drawingOnlyNumberCol == 0) {
		Byte* prev_ptr = m.ptr;
		CharTableSize cts;
		int charsize = 0;
		int head = 0;

		bookInitCharsForKeywordsSizeArg(OUT &cts, port, lnum, m.vcol, m.line, m.ptr);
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
		m.vcol = cts.cts_vcol;
		m.ptr = cts.cts_ptr;
		clear_chartabsize_arg(&cts);

		//When:
		//- 'cuc' is set, or
		//- the visual mode is active,
		//the end of the line may be before the start of the displayed part.
		if (m.vcol < m.bufferLen
				&& (virtual_active() || (VIsual_active && port->book == curPor->book))
		)
			m.vcol = m.bufferLen;

		//Handle a character that's not completely on the screen: Put ptr at that character but skip
		//the first few screen characters.
		if (m.vcol > m.bufferLen) {
			 m.vcol -= charsize;
			 m.ptr = prev_ptr;
		}
		if (m.bufferLen > m.vcol)
			m.cellsToSkip = m.bufferLen - m.vcol - head;

		//Adjust for when the inverted text is before the screen,
		//and when the start of the inverted text is before the screen.
		if (m.tocol <= m.vcol)
			m.fromcol = 0;
		ei (m.fromcol >= 0 && m.fromcol < m.vcol)
			m.fromcol = m.vcol;
	}

	//Correct hiliting for cursor that can't be disabled. Avoids having to check this for each
	//character
	if (m.fromcol >= 0) {
		if (c.noInvertCursor) {
			if ((ColNr)m.fromcol == port->virtCol) {
				//hiliting starts at cursor, let it start just after the cursor
				c.fromcol_prev = m.fromcol;
				m.fromcol = -1;
			} ei ((ColNr)m.fromcol < port->virtCol)
				//restart hiliting after the cursor
				c.fromcol_prev = port->virtCol;
		}
		if (m.fromcol >= m.tocol)
			m.fromcol = -1;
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
		if (!(port == curPor && VIsual_active)) {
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
	return m.row;
}

//}}}
//}}}
//{{{tabpanel

private int tpl_is_vert = false;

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

	if (tpl_is_vert) {
		if (isRight) {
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
	Boole isRight = uiGetIsTabpanelRight();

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
		flags = screenDecosP[lineStartsP[row] + col].flags;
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
		if (screenDecosP[lineStartsP[visibleRowsG - 2] + visibleColsG - 1].hiId == 0) {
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
		screenTextP[off] = ' ';
		screenLinesUCG[off] = ZERO;
	} else {
		//composing chars
		for (Unt i = 0; i + 1 < MAX_COMBINED_SYMBOLS; ++i) {
			screenLinesCG[MAX_COMBINED_SYMBOLS * off + i] = cell.chars[i + 1];
			if (cell.chars[i + 1] == 0)
				break;
		}
		if (c >= 0x80 || (MAX_COMBINED_SYMBOLS > 0 && screenLinesCG[MAX_COMBINED_SYMBOLS * off] != 0)) {
			 screenTextP[off] = ' ';
			 screenLinesUCG[off] = c;
		} else {
			 screenTextP[off] = c;
			 screenLinesUCG[off] = ZERO;
		}
	}
	screenDecosP[off] = cellToDecoration(cell.deco.flags, cell.deco.fg, cell.deco.bg);
}

pub ColNr
drawGetScreenCol(int offset) {
	return screenColS[offset];
}

pub ColNr
drawGetOffset(int row) {
	return lineStartsP[row];
}

pub Boole
drawHasLines() {
	return screenTextP != null;
}

pub Byte
drawGetLine(int offset) {
	return screenTextP[offset];
}

pub S
drawGetLinesWithOffset(Unt row) {
	return screenTextP + lineStartsP[row];
}

pub Unt
drawGetScreenComposingChar(int offset, Unt composeInd) {
	return screenLinesCG[MAX_COMBINED_SYMBOLS * offset + composeInd];
}

pub Unt
drawGetScreenUnicodeChar(int offset) {
	return screenLinesUCG[offset];
}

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

		if (group->deflink)
			bagAdd_bool(dict, u8"default", VVAL_TRUE);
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

pub char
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
