#ifndef AVOID_DUPLICATION
#define FSK_KEYCODE     0x01   //prefer key code, e.g. K_DEL instead of DEL
#define FSK_KEEP_X_KEY  0x02   //don't translate xHome to Home key
#define FSK_IN_STRING   0x04   //true in string, double quote is escaped
#define FSK_SIMPLIFY    0x08   //simplify <C-H> and <A-x>
#define FSK_FROM_PART   0x10   //left-hand-side of mapping
STRUCT(VTermLineInfo);
#define COL_PROLOGUE_WIDTH 3
#define UPD_VALID_NO_UPDATE 5  //no new changes, keep the command line if possible
#define UPD_VALID          10  //book not changed, or changes marked with b_mod_*
#define UPD_INVERTED       20  //redisplay inverted part that changed
#define UPD_INVERTED_ALL   25  //redisplay whole inverted part
#define UPD_REDRAW_TOP     30  //display first w_upd_rows screen lines
#define UPD_SOME_VALID     35  //like UPD_NOT_VALID but may scroll
#define UPD_NOT_VALID      40  //book needs complete redraw
#define UPD_CLEAR          50  //screen messed up, clear it
#define HI_HAS_FG     1
#define HI_HAS_BG     2
#define HI_HAS_DECO   4
#define HI_IS_LINK    8
#define HI_HAS_UNDER 16
#define EMPTY_DECO  (Decoration){.hiId = HILITE_NULL, .fieldPresence = 0, .flags = 0}
int GET_SPECIAL_PTY_TYPE_FUNCTION(void);
extern char *UP, *BC, PC;
char *ptsname(int);
int grantpt(int);
#endif

enum HiliteId : unsigned char {
#define HI(a, b, c, d, e, f) HILITE_##a,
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
HILITE_NULL
#undef HI
};
int expand_terminal_opt(S pat, Expand* xp, RegMatch* rmp, OUT ExpandMatch* matches);
Decoration cellToDecoration(VTermDeco flags, VTermColor fg, VTermColor bg);
void uiPreserveFilesAndExit(void);
int uiRealWaitForChar(int fd, Long msec, OUT Boole* interrupted);
int mch_input_isatty(void);
void termInitProps(Boole all);
void f_terminalprops(Var*, Var* returnVar);
int set_termname(S termName);
void free_cur_term(void);
int add_termcap_entry(S name, int force);
void termInitTerminfo(S name);
void uiOutFlush(void);
void out_char(Unt c);
void out_str_nf(S s);
void out_str(S s);
void term_enable_mouse(int enable);
void term_set_winpos(int x, int y);
int uiGetPortPos(int* x, int* y, Long timeout);
void term_set_winsize(int height, int width);
void uiCheckWindowSize(void);
void clampScreenSize(void);
void uiNewWindowSize(void);
void shell_resized(void);
void shell_resized_check(void);
void uiSetWindowSize(int width, int height, Boole mustset);
void out_str_t_TI(void);
void out_str_t_BE(void);
void may_send_t_RK(void);
void termSetMode(TermInputMode tmode);
void uiInitTerminal(void);
void uiCloseAlternateScreen(void);
void uiCheckTerminalBehavior(void);
int termIsScreenBeingSwapped(void);
void scroll_start(void);
void cursor_on_force(void);
void cursor_on(void);
void cursor_off(void);
void cursor_sleep(void);
void cursor_unsleep(void);
void scroll_region_reset(void);
void clear_termcodes(void);
void termAddRecognizedTermcode(S name, S string, Boole isAtcFromTerm);
S find_termcode(S name);
void del_termcode(S name);
void set_mouse_topline(Portal* po);
int is_mouse_topline(Portal* po);
int termPutStrIntoTypeBuf(int offset, int slen, Text newText);
Unt decode_modifiers(int n);
int termTryParseTermcode(int max_offset, NULLABLE OUT Text buffer, OUT int* bufLen);
void get_stty(void);
void check_mouse_termcode(void);
S replace_termcodes(
	S from,
	S* bufP,
	ScriptId sid_arg,   //script ID to use for <SID>, or 0 to use scriptPosG
	Unt flags,
	OUT Boole* didSimplify,
	Boole recognizeRawKeycodes
);
Unt simplify_key(Unt key, Unt* modifiers);
void show_termcodes(Unt flags);
S get_special_key_name(Unt c, int modifiers);
int get_special_key_code(S name);
int show_one_termcode(S name, S code, int printit);
int termFindSpecialKey(
	OUT Byte** srcp,
	OUT Unt* modp,
	Unt flags,      //FSK_ values
	OUT Boole* didSimplify //found <C-H> or <A-x>
);
int termFindSpecialKey_in_table(Unt c);
int special_to_buf(Unt key, Unt modifiers, int escape_ks, OUT S dst);
int trans_special(
	OUT Byte** srcp,
	S dst,
	Unt flags,      //FSK_ values
	int escape_ks,   //escape K_SPECIAL bytes in the character
	OUT Boole* didSimplify  //FSK_SIMPLIFY and found <C-H> or <A-x>
);
int setup_slavepty(int fd);
int openpty(char **ttyn);
int mch_isatty(int fd);
void ui_write(S s, int len, int console);
void ui_inBytendo(S s, int len);
int ui_inchar(OUT S buf, int maxlen, Long wtime, int changeCnt);
Boole waitForChar(Long msec, OUT Boole* interrupted, Boole ignore_input);
int ui_char_avail(void);
void ui_delay(Long msec_arg, Boole ignoreinput);
int uiGetWindowSize(void);
void uiBreakcheck(void);
void uiBreakcheck_force(Boole force);
int eeIsInputBufFull(void);
int eeIsInputBufEmpty(void);
S get_input_buf(void);
void set_input_buf(S p, Boole overwrite);
void add_to_input_buf(S s, int len);
void add_to_input_buf_csi(S str, int len);
void f_test_feedinput(Arr(Var) argvars, Var*);
int read_from_input_buf(S buf, Long maxlen);
void fill_input_buf(Boole exit_on_error);
void uiCursorShape(void);
void ui_focus_change(int in_focus);
void mch_calc_cell_size(CellSize* cs_out);
int mch_get_shellsize(void);
void drawInit();
int screen_get_current_line_off(void);
void resetActiveDeco(void);
int stl_connected(Portal* po);
int drawGetKeymapStr(Portal* po, OUT Text buf);
void screen_putchar(int c, Unt row, Unt col, char decoFlags);
void screen_getbytes(int row, int col, Byte* bytes, OUT Byte* decoFlags);
void drawText(S text, Unt row, Unt col, Byte decoFlags);
void drawTextLen(
	S text,
	int textlen,
	Unt row,
	int col,
	Byte decoFlagsArg
);
void end_search_hl(void);
void drawStopHilite(void);
void reset_cterm_colors(void);
void fillRowsWithTwoChars(
	Unt start_row,
	Unt end_row,
	Unt start_col,
	Unt end_col,
	Unt c1,
	Unt c2,
	Decoration deco
);
void drawCheckShouldBeDelay(Boole check_msg_scroll);
Boole screen_valid(Boole doclear);
void drawAllocScreen(Boole doclear);
void free_screenlines(void);
int screenclear(void);
void drawResetCursorPosition(void);
void drawMoveCursor(int row, int col);
void setcursor(void);
void setcursor_mayforce(int force);
int insertLinesIntoPortal(
	Portal* po,
	int row,
	int line_count,
	int invalid,
	int mayclear
);
int deleteLinesFromPortal(
	Portal   *po,
	int      row,
	int      line_count,
	int      invalid,
	int      mayclear,
	Unt      clearHiId       //for clearing lines
);
int drawInsertLines(
	int off,
	int row,
	int line_count,
	int end,
	int clearHiId,
	Portal* po       //NULL or portal to use width from
);
int drawDeleteLinesFromScreen(
	int off,
	int row,
	int line_count,
	int end,
	Int clearHiId,   //used for clearing lines
	Portal* po      //NULL or portal to use width from
);
int skip_showmode(void);
int showmode(void);
void unshowmode(int force);
void clearmode(void);
Unt statusLineNextChar(OUT Decoration* deco, Portal* po);
int redrawing(void);
void computeColumnsForRulerAndCommand(void);
int screen_screencol(void);
int screen_screenrow(void);
S set_chars_option(S newVal, Boole isListchars, OUT ErrBuilder* errb);
S drawSetFillChars(S newVal, OUT ErrBuilder* errb);
S drawSetListChars(S newVal, OUT ErrBuilder* errb);
S get_fillchars_name(Expand *, int idx);
S get_listchars_name(Expand *, int idx);
S check_chars_options(S newVal);
int drawUpdateScreen(Unt type_arg);
void redrawPortalStatusLine(Portal* po, Boole ignore_pum);
void drawShowRuler(Boole always);
void drawUpdateCurBook(Unt type);
void redraw_after_callback(Boole call_drawUpdateScreen, Boole do_message);
void redraw_later(int type);
void redrawPortLater(Portal* po, Unt type);
void redraw_later_clear(void);
void redraw_all_later(Unt type);
void redraw_all_portals_later(int type);
void drawSetMustRedraw(Unt type);
void drawCurBookLater(int type);
void drawBookLater(Book* book, int type);
void drawBookLineLater(Book* book, LineNr lnum);
void drawBookAndStatusLater(Book* book, int type);
void status_redraw_all(void);
void drawAllStatusLinesOfCurBookLater(void);
void redraw_statuslines(void);
void redrawAllStatusLinesInFrame(Frame *fr);
void drawPortLineLater(Portal* po, LineNr lnum);
void redrawPortRangeLater(Portal* po, LineNr first, LineNr last);
int text_prop_position(
	Portal* po,
	TextProp* t,
	OUT Text* extraBytes, //virtual text
	OUT int* numDecoCells //decoration cells, NULL if not used
);
void draw_tabpanel(Boole isRight);
int uiValidateTabpanelopt(S new);
int tabpanel_width(void);
int tabpanel_leftcol(void);
Unt get_tabNr_on_tabpanel(void);
Boole uiGetIsTabpanelRight();
void f_screenattr(Arr(Var) argvars, Var* returnVar);
void f_screenchar(Arr(Var) argvars, Var* returnVar);
void f_screenchars(Arr(Var) argvars, Var* returnVar);
void f_screencol(Arr(Var), Var* returnVar);
void f_screenrow(Arr(Var), Var* returnVar);
void f_screenstring(Arr(Var) argvars, Var* returnVar);
void drawMsgScrollUp(void);
void drawMsgSetCharAtOffset(Unt c, int off, ScreenCell cell);
ColNr drawGetScreenCol(int offset);
ColNr drawGetOffset(int row);
Boole drawHasLines();
Byte drawGetLine(int offset);
S drawGetLinesWithOffset(Unt row);
void initHilite();
void doHilite(S line, Boole forceit, Boole init);
Short hiliteGroupByName(Text name);
Decoration decosByHiliteName(Text name);
Boole hiliteExists(Text name);
S syn_id2name(Unt id);
Byte decorationByHiliteId(Short hiId);
Byte syn_id2colors(Short hiId, OUT VTermColor* fgp, OUT VTermColor* bgp);
void setCompletionContextInHiliteCommand(OUT Expand* xp, S arg);
Text getHiliteGroupName(Expand*, int id);
S getHiliteGroupNameAsCString(Expand *xp, int id);
int expandHiliteGroup(
	S pattern,
	Expand* xp,
	RegMatch* rmp,
	OUT ExpandMatch* matches
);
void f_hlget(Arr(Var) argvars, OUT Var* returnVar);
VTermDeco getDecoFlags(Short hiId);
Decoration getFullDecoration(Short hiId);
Boole decoEq(Decoration a, Decoration b);
void c_echohl(Invocation* invo);
void f_hlID(Arr(Var) argvars, OUT Var* returnVar);
void f_hlexists(Arr(Var) argvars, OUT Var* returnVar);
