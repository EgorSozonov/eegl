#ifndef AVOID_DUPLICATION
STRUCT(VTermLineInfo);
int WCWIDTH_FUNCTION(uint32_t ucs);
int IS_COMBINING_FUNCTION(Unt codepoint);
int GET_SPECIAL_PTY_TYPE_FUNCTION(void);
#endif

void init_job_options(JobOptions *opt);
int expand_terminal_opt(S pat, Expand* xp, RegMatch* rmp, OUT ExpandMatch* matches);
Boole term_job_running(Terminal* term);
int term_job_running_not_none(Terminal *term);
int term_none_open(Terminal *term);
int term_confirm_stop(Book* book);
int term_check_timers(int next_due_arg, ProfTime* now);
int send_keys_to_term(Terminal *term, Unt c, int modmask, int typed);
int terminal_is_active(void);
Decoration cellToDecoration(VTermDeco flags, VTermColor fg, VTermColor bg);
void term_channel_closing(Channel* ch);
void term_channel_closed(Channel* ch);
void term_check_channel_closed_recently(void);
void term_update_colors_all(void);
S term_get_status_text(Terminal* term);
void term_clear_status_text(Terminal* term);
void f_term_list(Arr(Var), Var* returnVar);
void term_send_eof(Channel* ch);
Job* term_getjob(Terminal* term);
void preserve_exit(void);
int uiRealWaitForChar(int fd, Long msec, OUT Boole* interrupted);
int mch_input_isatty(void);
void ui_write(S s, int len, int console);
void ui_inBytendo(S s, int len);
int ui_inchar(
	OUT S buf,
	int maxlen,
	long wtime,       //don't use "time", MIPS cannot handle it
	int changeCnt
);
Boole waitForChar(long msec, OUT Boole* interrupted, Boole ignore_input);
int ui_char_avail(void);
void ui_delay(Long msec_arg, Boole ignoreinput);
int ui_get_shellsize(void);
void ui_set_shellsize(int);
int uiGetPortPos(int* x, int* y, Long timeout);
void ui_breakcheck(void);
void ui_breakcheck_force(Boole force);
int eeIsInputBufFull(void);
int eeIsInputBufEmpty(void);
S get_input_buf(void);
void set_input_buf(S p, Boole overwrite);
void add_to_input_buf(S s, int len);
void add_to_input_buf_csi(S str, int len);
void f_test_feedinput(Arr(Var) argvars, Var*);
int read_from_input_buf(S buf, long maxlen);
void fill_input_buf(Boole exit_on_error);
void read_error_exit(void);
void ui_cursor_shape(void);
Unt check_col(Unt col);
Unt check_row(Unt row);
long scroll_line_len(LineNr lnum);
LineNr ui_find_longest_lnum(void);
void ui_focus_change(int in_focus);
int mch_report_winsize(int fd, int rows, int cols);
void mch_set_shellsize(void);
void mch_calc_cell_size(CellSize* cs_out);
int mch_get_shellsize(void);
int uiValidateTabpanelopt(S new);
int tabpanel_width(void);
int tabpanel_leftcol(void);
void draw_tabpanel(void);
Unt get_tabNr_on_tabpanel(void);
