//EEGL - the Extensible development Environment for GNU/Linux
//Licensed under GPLv3, see the LICENSE file (c) Egor Sozonov

//## hilite.c: hiliting text

#include "base.h"
#include "eegl.h"
#include "h/book.h"
#include "h/data.h"
#include "h/do.h"
#include "h/strings.h"
#include "h/eval.h"
#include "h/draw.h"
#define AVOID_DUPLICATION
#include "h/hilite.h"
#undef AVOID_DUPLICATION
#include "h/message.h"
#include "h/regexp.h"
#include "h/script.h"

#include <assert.h> //for assert()
#include <libintl.h> //for gettext
#include <string.h> //for memcmp()
#include <stddef.h> //for offsetof

//{{{types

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

//For the current state we need to remember more than just the idx.
//When matchEndPos.lnum is 0, the items other than si_idx are unknown.
//(The end positions have the column number of the next char)
typedef struct state_item {
	int si_idx;         //index of syntax pattern or KEYWORD_IDX
	Short hiId;         //highlight group ID for keywords
	int transparentHiId;      //idem, transparency removed
	int matchLnum;      //lnum of the match
	int matchStartCol;      //starting column of the match
	PosNoVirt matchEndPos;      //just after end posn of the match
	PosNoVirt hiStartPos;      //start position of the highlighting
	PosNoVirt hiEndPos;      //end position of the highlighting
	PosNoVirt endPattEndPos;      //end position of end pattern
	int si_end_idx;      //group ID for end pattern or zero
	int si_ends;      //if match ends before matchEndPos
	char flags;      //decorations in this state
	Long si_flags;      //HL_HAS_EOL flag in this state, and HL_SKIP* for nextList
	Short* si_containsHiId;      //list of contained groups
	Short* nextList;      //nextgroup IDs after this item ends
	RegExternalMatch *si_extmatch;   //\z(...\) matches from start pattern
} StateItem;

//struct passed to in_id_list()
typedef struct {
	int   inc_tag;   //":syn include" unique tag
	Short   hiId;      //highlight group ID of item
	Short* containedInHiId;   //cont.in group IDs, if non-zero
} SyntaxInfo;

//different types of offsets that are possible
#define SPO_MS_OFF   0   //match  start offset
#define SPO_ME_OFF   1   //match  end   offset
#define SPO_HS_OFF   2   //hilite start offset
#define SPO_HE_OFF   3   //hilite end   offset
#define SPO_RS_OFF   4   //region start offset
#define SPO_RE_OFF   5   //region end   offset
#define SPO_LC_OFF   6   //leading context offset
#define SPO_COUNT    7

//The patterns that are being searched for are stored in a syn_pattern.
//A match item consists of one pattern.
//A start/end item consists of n start patterns and m end patterns.
//A start/skip/end item consists of n start patterns, one skip pattern and m
//end patterns.
//For the latter two, the patterns are always consecutive: start-skip-end.
//
//A character offset can be given for the matched text (_m_start and _m_end)
//and for the actually highlighted text (_h_start and _h_end).
//
//Note that ordering of members is optimized to reduce padding.
typedef struct syn_pattern {
	char sp_type;      //see SPTYPE_ defines below
	char syncing;      //this item used for syncing
	Short patternHiId; //highlight group ID of pattern
	Short sp_off_flags; //see below
	int sp_offsets[SPO_COUNT];   //offsets
	Unt sp_flags;      //see HL_ defines below
	Boole sp_ic;         //ignore-case flag for prog
	int sp_sync_idx;      //sync item index (syncing only)
	int sp_line_id;      //ID of last line where tried
	int sp_startcol;      //next match in sp_line_id line
	Short* sp_containsHiId;      //cont. group IDs, if non-zero
	Short* sp_next_list;      //next group IDs, if non-zero
	SyntaxInfo syntax;      //struct passed to in_id_list()
	S pattern;      //regexp to match, pattern
	RegProg* prog;      //regexp to match, program
} SyntaxPattern;

typedef int SynTime;

//Struct to reduce the number of arguments to get_syn_options(), it's used very often.
typedef struct {
	int flags;      //flags for contained and transparent
	int keyword;   //true for ":syn keyword"
	int* sync_idx;   //syntax item for "grouphere" argument, NULL if not allowed
	Boole has_containsHiId;   //true if "containsHiId" can be used
	Short* containsHiId;   //group IDs for "contains" argument
	Short* containedInHiId;   //group IDs for "containedin" argument
	Short* next_list;   //group IDs for "nextgroup" argument
} SynOptArg;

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

	if (!updating_screen)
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
