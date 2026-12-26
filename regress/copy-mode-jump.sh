#!/bin/sh

. ./regress-common.inc

# Tests for copy-mode jump-hint and jump-select: single-cell progressive hints,
# smartcase, Space matching whitespace and tabs, Backspace undo, Escape restore,
# -c and -P flags, line numbers, wide characters, position mask, and vi/emacs
# selection bounds.

PATH=/bin:/usr/bin
TERM=screen
LC_ALL=C.UTF-8
export LC_ALL

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)
TMP=$(test_tmpdir) || exit 1
TMUX_TMPDIR="$TMP"
export TMUX_TMPDIR
TMUX="$TEST_TMUX -LtestA$$ -f/dev/null"
OUT="$TEST_TMUX -LtestB$$ -f/dev/null"

cleanup()
{
	stop_server $OUT || exit 1
	stop_server $TMUX || exit 1
	rm -rf "$TMP"
}
trap cleanup 0
trap 'exit 1' 1 2 3 15

fail()
{
	echo "$1" >&2
	exit 1
}

cap()
{
	$OUT capture-pane -p -t out:0 2>/dev/null
}

keys()
{
	$TMUX send -K "$@" || fail "send -K $* failed"
}

disp()
{
	$TMUX display -p "$1" 2>/dev/null
}

clear_buffers()
{
	while $TMUX delete-buffer 2>/dev/null; do :; done
}

show_text()
{
	$TMUX respawn-pane -k -t test:0 "printf '$1'; cat" || exit 1
	wait_for_text "$2" $TMUX capture-pane -p -t test:0 ||
	    fail "pane text not shown: $2"
}

LINE="Matches whose hint finishes on this keystroke (unique leaves)"
LINE="$LINE use a primary style; matches that still share"

$TMUX new -d -s test -x 120 -y 12 "printf '%s\nabc\tdef 好z\n' '$LINE'; cat" ||
    exit 1
wait_for_text "abc" $TMUX capture-pane -p -t test:0 || exit 1
$TMUX set -g mode-keys vi || exit 1
$TMUX set -g copy-mode-jump-alphabet knopq || exit 1
$TMUX bind -Tcopy-mode-vi s send -X jump-hint || exit 1
$TMUX bind -Tcopy-mode-vi Space send -X jump-select || exit 1
$TMUX bind -Tcopy-mode Space send -X jump-select || exit 1
$TMUX bind -Tcopy-mode-vi C send -X jump-select -c || exit 1
$TMUX bind -Tcopy-mode-vi P send -X jump-select -P || exit 1

$OUT new -d -s out -x 120 -y 13 "exec $TMUX attach" || exit 1
wait_for_clients 1 $TMUX || exit 1
wait_for_text "Matches whose hint" cap || exit 1

# 1. jump-hint: prompt, no-match feedback, smartcase, single match auto-jump.
$TMUX copy-mode || exit 1
$TMUX send -X history-top || exit 1
keys s
wait_for_text "(jump?)" cap || fail "missing (jump?)"
keys x
wait_for_text "(no matches)" cap || fail "missing (no matches)"
keys BSpace
wait_for_text "[0/0]" cap || fail "BSpace did not exit jump-hint"
if cap | grep -Fq "(jump?)" || cap | grep -Fq "(no matches)"; then
	fail "jump prompt lingered after BSpace"
fi

# Lowercase 'm' matches 'M' and 'm'. Word-starts ('Matches', 'matches') get
# priority over mid-word 'm' in 'primary'.
keys s m
wait_for_text "Mktches" cap || fail "smartcase did not label 'M'"
wait_for_text "mntches" cap || fail "did not label 'm' in matches"
wait_for_text "primory" cap || fail "did not label 'm' in primary"

# Backspace from PICK returns to CHAR; uppercase 'M' auto-jumps to (0,0).
keys BSpace
wait_for_text "(jump?)" cap || fail "BSpace in PICK did not return to CHAR"
keys M
wait_for_output "0,0" disp '#{copy_cursor_x},#{copy_cursor_y}' ||
    fail "single uppercase match did not jump to 0,0"

# 2. Multi-character hints shown upfront, Backspace undo after jump, and
# Space matching whitespace/tab.
$TMUX set -g copy-mode-jump-alphabet kx || exit 1
keys s m
wait_for_text "Mktches" cap || fail "missing 1-char hint for word-start Matches"
wait_for_text "mxkches" cap || fail "missing 2-char hint for word-start matches"
wait_for_text "primxxy" cap || fail "missing 2-char hint for mid-word primary"
keys x
wait_for_text "Matches" cap || fail "narrowing did not hide non-matching hints"
wait_for_text "mxkches" cap || fail "narrowing hid remaining 2-char hint"
wait_for_text "primxxy" cap || fail "narrowing hid remaining 2-char hint"
keys x
wait_for_output "71,0" disp '#{copy_cursor_x},#{copy_cursor_y}' ||
    fail "2-char hint did not jump to primary"
keys BSpace
wait_for_text "primxxy" cap || fail "BSpace after jump did not reopen hints"
wait_for_text "Mktches" cap || fail "BSpace after jump did not restore k hint"
keys Escape
wait_for_output "0,0" disp '#{copy_cursor_x},#{copy_cursor_y}' ||
    fail "Escape moved cursor"

keys s Space
wait_for_text "(jump)" cap || fail "Space did not trigger whitespace hints"
cap | grep -Fq "abc     def" && fail "tab in 'abc\tdef' was not labeled"
keys Escape

# Fallback when copy-mode-jump-alphabet has fewer than two unique characters.
$TMUX set -g copy-mode-jump-alphabet a || exit 1
keys s m
wait_for_text "Matches" cap || fail "short alphabet did not keep natural 'a'"
wait_for_text "mstches" cap || fail "short alphabet did not fall back for 2nd match"
wait_for_text "primdry" cap || fail "short alphabet did not fall back for 3rd match"
keys Escape

# 3. jump-select: start -> end forward-only + instant copy while staying open.
$TMUX set -g copy-mode-jump-alphabet knopq || exit 1
$TMUX send -X history-top || exit 1
clear_buffers
keys Space
wait_for_text "(start?)" cap || fail "missing (start?)"
keys m
wait_for_text "primory" cap || fail "missing Step 1 hints"
keys o
wait_for_text "(end?)" cap || fail "Step 1 did not advance to (end?)"
wait_for_output "1" disp '#{selection_present}' ||
    fail "Step 1 did not begin selection"

# Step 2 must not label 't's before 'm' of primary; word-end 't' of 'that' gets 'k'.
keys t
wait_for_text "Matches whose hint finishes" cap ||
    fail "Step 2 overwrote text before start"
wait_for_text "stnle; matohes tpatkstqll share" cap ||
    fail "Step 2 hints incorrect"

keys o
wait_for_output "mary style; mat" $TMUX show-buffer ||
    fail "jump-select did not copy expected text"
wait_for_output "1" disp '#{pane_in_mode}' ||
    fail "jump-select exited copy mode unexpectedly"
wait_for_output "1" disp '#{selection_present}' ||
    fail "jump-select cleared selection highlight"

# Backspace immediately after jump-select reopens Step 2 hints to adjust end.
keys BSpace
wait_for_text "stnle; matohes tpatkstqll share" cap ||
    fail "BSpace after jump-select did not reopen Step 2 hints"
keys k
wait_for_output "mary style; matches that" $TMUX show-buffer ||
    fail "re-picking end after BSpace did not update copy"

# Another non-BSpace key clears final undo and runs normally.
keys l BSpace
if cap | grep -Fq "(end"; then
	fail "non-BSpace key did not clear final undo"
fi

# Re-establish initial selection before Backspace undo chain tests.
keys Escape
$TMUX send -X history-top || exit 1
keys Space m o t o
wait_for_output "mary style; mat" $TMUX show-buffer ||
    fail "re-select before undo chain failed"

# 4. Backspace undo from Step 2 all the way back, preserving prior selection.
$TMUX set -g copy-mode-jump-alphabet kx || exit 1
keys Space
wait_for_text "(start?)" cap || fail "missing second (start?)"
keys m
wait_for_text "mktches" cap || fail "missing kx Step 1 hints"
keys x x
wait_for_text "(end?)" cap || fail "did not enter Step 2 with kx"
keys q
wait_for_text "(no matches)" cap || fail "Step 2 0 matches lost (end?)"
keys t x
wait_for_text "(end)" cap || fail "narrowing in Step 2 failed"
keys BSpace
wait_for_text "(end)" cap || fail "BSpace did not pop hint prefix"
keys BSpace
wait_for_text "(end?)" cap || fail "BSpace did not return to (end?)"
keys BSpace
wait_for_text "mktches" cap || fail "BSpace did not return to Step 1 hints"
keys BSpace
wait_for_text "(start?)" cap || fail "BSpace did not return to (start?)"
keys BSpace
wait_for_output "1" disp '#{selection_present}' ||
    fail "undo out of jump-select lost prior selection"
wait_for_output "mary style; mat" $TMUX show-buffer ||
    fail "undo altered paste buffer"

# Escape during Step 2 restores original selection and cursor.
keys Space M
wait_for_text "(end?)" cap || fail "single Step 1 match did not enter Step 2"
keys Escape
wait_for_output "1" disp '#{selection_present}' ||
    fail "Escape during Step 2 lost prior selection"

# Backspace on auto-jumped single Step 1/2 matches steps back cleanly.
keys Escape
wait_for_output "0" disp '#{selection_present}' || fail "clear selection failed"
keys Space M '\;'
wait_for_output "1" disp '#{selection_present}' ||
    fail "single end ';' did not select"
EXP="Matches whose hint finishes on this keystroke (unique leaves)"
EXP="$EXP use a primary style;"
wait_for_output "$EXP" $TMUX show-buffer ||
    fail "single end ';' did not copy"
keys BSpace
wait_for_text "(end?)" cap ||
    fail "BSpace from single end did not return to (end?)"
keys BSpace
wait_for_text "(start?)" cap ||
    fail "BSpace from single start did not go to (start?)"
keys BSpace
wait_for_output "0" disp '#{selection_present}' ||
    fail "BSpace out of single start left selection"

# 5. Emacs mode inclusive selection check.
$TMUX set -g copy-mode-jump-alphabet knopq || exit 1
$TMUX set -g mode-keys emacs || exit 1
$TMUX send -X cancel || exit 1
$TMUX copy-mode || exit 1
$TMUX send -X history-top || exit 1
clear_buffers
keys Space m o t o
wait_for_output "mary style; mat" $TMUX show-buffer ||
    fail "emacs jump-select missed end cell"
wait_for_output "1" disp '#{pane_in_mode}' ||
    fail "emacs jump-select exited copy mode"

# 6. -c flag, -P flag, wide characters, tabs, and position indicator mask.
$TMUX set -g mode-keys vi || exit 1
$TMUX send -X cancel || exit 1
show_text 'col1\tcol2 好x   rightend\n' 'rightend'
$TMUX copy-mode || exit 1
clear_buffers
keys P 1 x
wait_for_output "1" disp '#{selection_present}' || fail "-P did not select"
if $TMUX show-buffer >/dev/null 2>&1; then
	fail "-P created a paste buffer"
fi
keys C 1 x
wait_for_output '1	col2 好x' $TMUX show-buffer ||
    fail "-c jump-select failed on tab + wide char"
wait_for_output "0" disp '#{pane_in_mode}' ||
    fail "-c did not exit copy mode"

# Adjacent 2-char hints shift right cleanly without dropping hints.
show_text 'tttt end\n' 'end'
$TMUX copy-mode || exit 1
$TMUX send -X history-top || exit 1
$TMUX set -g copy-mode-jump-alphabet kx || exit 1
keys s t
wait_for_text "tkkkxxkxx" cap ||
    fail "adjacent 2-char hints overlapped or dropped"
keys Escape
$TMUX send -X cancel || exit 1

# Position indicator on row 0 masks hints underneath it; line numbers work.
PAD=$(printf '%110s' '' | tr ' ' '.')
show_text "${PAD}Z\n" 'Z'
$TMUX copy-mode || exit 1
$TMUX send -X line-numbers-on || exit 1
keys s Z
wait_for_text "(no matches)" cap ||
    fail "masked cell under position indicator was still matched"
keys Escape
$TMUX send -X cancel || exit 1

show_text 'col1\tcol2 end\n' 'col2'
$TMUX copy-mode || exit 1
$TMUX send -X line-numbers-on || exit 1
clear_buffers
keys Space 1 2
wait_for_output '1	col2' $TMUX show-buffer ||
    fail "jump-select with line numbers failed"

# 7. Natural-next-char hints preserve text and only override collisions.
$TMUX send -X cancel || exit 1
show_text 'I want to copy this from copy\n' 'from copy'
$TMUX copy-mode || exit 1
$TMUX send -X history-top || exit 1
$TMUX set -g copy-mode-jump-alphabet asdfqwerzxcvjklmiuopghtybn || exit 1
keys s c
wait_for_text "I want to copy this from capy" cap ||
    fail "natural-next-char hint did not preserve first 'copy' and override second"
keys Escape

# 8. Word-boundary prioritization on --flag=value.
$TMUX send -X cancel || exit 1
show_text 'affix --flag=value\n' '--flag=value'
$TMUX copy-mode || exit 1
$TMUX send -X history-top || exit 1
$TMUX set -g copy-mode-jump-alphabet kx || exit 1
keys s f
wait_for_text "afxkxx--fkag=value" cap ||
    fail "word-start 'f' in --flag=value did not beat closer mid-word 'f'"
keys Escape

exit 0
