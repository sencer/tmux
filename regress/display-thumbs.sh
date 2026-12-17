#!/bin/sh

. ./regress-common.inc

# Tests of display-thumbs: choosing matches by typing hints (lower case for
# thumbs-command, upper case for thumbs-upcase-command), commands for kinds,
# custom patterns with thumbs-patterns, -x and -N, OSC 8 hyperlinks,
# multi-selection, the selection keys, the mouse, and errors.
#
# Keys must come from a client, so a second server provides one: an inner
# "tmux attach" runs inside a pane of the second server and keys are sent to
# that pane.

PATH=/bin:/usr/bin
TERM=screen
LC_ALL=C.UTF-8
export LC_ALL

[ -z "$TEST_TMUX" ] && TEST_TMUX=$(readlink -f ../tmux)
TMP=$(test_tmpdir) || exit 1
TMUX_TMPDIR="$TMP"
export TMUX_TMPDIR
TMUX="$TEST_TMUX -LtestA$$ -f/dev/null"
TMUX2="$TEST_TMUX -LtestB$$ -f/dev/null"

cleanup()
{
	stop_server $TMUX || exit 1
	stop_server $TMUX2 || exit 1
	rm -rf "$TMP"
}
trap cleanup EXIT

fail()
{
	echo "$1" >&2
	exit 1
}

# capture the screen rendered by the inner client
capture()
{
	$TMUX2 capture-pane -p -t out:0 2>/dev/null
}

# type keys into the inner client
type_keys()
{
	$TMUX2 send-keys -t out:0 "$@" || fail "send-keys $* failed"
}

buffer()
{
	$TMUX show-buffer 2>/dev/null
}

clear_buffers()
{
	while $TMUX delete-buffer 2>/dev/null; do :; done
}

option()
{
	$TMUX show -gv "$1" 2>/dev/null
}

# check the text typed into the pane by an upper case hint
typed_line()
{
	capture | grep -q -x '10.1.2.3'
}

# show $text in the pane
show()
{
	$TMUX respawn-pane -k -t aaa:0 "printf '$1'; cat" || exit 1
	wait_for_text "$2" capture || fail "pane text not shown: $2"
}

# check $text is not shown because a hint covers it
covered()
{
	! capture | grep -F -q "$1"
}

# open the hints and wait for $text to be covered by a hint
open_thumbs()
{
	text=$1
	shift
	$TMUX display-thumbs -t aaa:0 "$@" || fail "display-thumbs $* failed"
	wait_until covered "$text" || fail "no hints shown over $text"
}

$TMUX new-session -d -s aaa -x 80 -y 24 cat || exit 1
$TMUX set -g thumbs-alphabet ab || exit 1

$TMUX2 new-session -d -s out -x 80 -y 24 "$TMUX attach -t aaa" || exit 1
wait_for_clients 1 $TMUX || fail "no client attached to test server"

# --- hints start from the bottom and copy the text ------------------------
show 'see 10.1.2.3 and deadbeef12\n' 'see 10.1.2.3'
open_thumbs 'see 10.1.2.3'
capture | grep -F -q 'b0.1.2.3' || fail "no hint b for 10.1.2.3"
capture | grep -F -q 'aeadbeef12' || fail "no hint a for deadbeef12"
type_keys b
wait_for_output '10.1.2.3' buffer || fail "b did not copy 10.1.2.3"
wait_for_text 'see 10.1.2.3' capture || fail "hints not removed"

# --- a key which is not a hint removes the hints ----------------------------
clear_buffers
open_thumbs 'see 10.1.2.3'
type_keys z
wait_for_text 'see 10.1.2.3' capture || fail "z did not remove hints"
[ -z "$(buffer)" ] || fail "z ran a command"

# --- an upper case hint types the text into the pane -------------------------
open_thumbs 'see 10.1.2.3'
type_keys B
wait_until typed_line || fail "B did not type the text"
[ -z "$(buffer)" ] || fail "B copied the text"

# --- commands, placeholders and kinds ------------------------------------
show 'see 10.1.2.3 and deadbeef12\n' 'see 10.1.2.3'
open_thumbs 'see 10.1.2.3' 'set -g @t "%1%|%2%"'
type_keys b
wait_for_output '10.1.2.3|ip' option @t || fail "command not run"

$TMUX set -g thumbs-command[1] 'hash=set -g @h "%1%"' || exit 1
open_thumbs 'see 10.1.2.3'
type_keys a
wait_for_output 'deadbeef12' option @h || fail "hash command not run"
$TMUX set -gu thumbs-command || exit 1

# --- custom patterns ------------------------------------------------------
show 'id=abc_123 on 10.9.9.9\n' 'id=abc_123'
$TMUX set -g thumbs-patterns[0] 'ident=id=[a-z_0-9]+' || exit 1
open_thumbs 'id=abc_123' 'set -g @p "%1%|%2%"'
type_keys b
wait_for_output 'id=abc_123|ident' option @p || fail "thumbs-patterns"
$TMUX set -gu thumbs-patterns || exit 1

open_thumbs 'on 10.9.9.9' -N -x 'on [0-9.]+' 'set -g @x "%1%|%2%"'
capture | grep -F -q 'id=abc_123' || fail "-N did not remove built-ins"
type_keys a
wait_for_output 'on 10.9.9.9|custom' option @x || fail "-x"

# --- -P right puts the hint at the end ---------------------------------------
show 'on 10.9.9.9\n' 'on 10.9.9.9'
open_thumbs 'on 10.9.9.9' -P right
capture | grep -F -q 'on 10.9.9.a' || fail "hint not on the right"
type_keys Escape
wait_for_text 'on 10.9.9.9' capture || fail "Escape did not remove hints"
$TMUX display-thumbs -t aaa:0 -P bad 2>&1 | grep -F -q 'unknown position' ||
	fail "bad position accepted"

# --- OSC 8 hyperlinks -------------------------------------------------------
show 'go \033]8;;https://example.com/x\033\\here\033]8;;\033\\ now\n' 'go here'
open_thumbs 'go here' 'set -g @l "%1%|%2%"'
type_keys a
wait_for_output 'https://example.com/x|link' option @l || fail "OSC 8 link"
$TMUX display-thumbs -t aaa:0 -O 'set -g @o x' || exit 1
sleep 0.2
[ -z "$(option @o)" ] || fail "-O matched a link"

# --- multi-selection -------------------------------------------------------
show 'one 10.1.1.1 two 10.2.2.2\n' 'one 10.1.1.1'
open_thumbs 'one 10.1.1.1' -m -M 'set -g @m "%1%"'
type_keys z b a Space
wait_for_output '10.1.1.1 10.2.2.2' option @m || fail "multi-selection"
open_thumbs 'one 10.1.1.1' 'set -g @e x'
type_keys Space Escape
sleep 0.2
[ -z "$(option @e)" ] || fail "Escape in multi-selection ran a command"

# --- selection keys ---------------------------------------------------------
clear_buffers
open_thumbs 'one 10.1.1.1'
type_keys Enter
wait_for_output '10.2.2.2' buffer || fail "Enter did not choose bottom match"
open_thumbs 'one 10.1.1.1'
type_keys Up Enter
wait_for_output '10.1.1.1' buffer || fail "Up and Enter"

# --- the mouse --------------------------------------------------------------
$TMUX set -g mouse on || exit 1
$TMUX bind -n MouseUp1Pane 'set -g @leaked 1' || exit 1
$TMUX set -gu @leaked 2>/dev/null || true
clear_buffers
open_thumbs 'one 10.1.1.1'
type_keys -l "$(printf '\033[<0;6;1m')"
sleep 0.1
[ -z "$(buffer)" ] || fail "stray mouse release chose match"
type_keys -l "$(printf '\033[<0;6;1M\033[<0;6;1m')"
wait_for_output '10.1.1.1' buffer || fail "click did not choose match"
sleep 0.1
[ -z "$(option @leaked)" ] || fail "mouse release leaked through"
$TMUX unbind -n MouseUp1Pane || exit 1
$TMUX set -g mouse off || exit 1

# --- typing a prefix moves the selection to a visible match ------------------
show 'x 10.0.0.1 y 10.0.0.2 z 10.0.0.3\n' 'x 10.0.0.1'
open_thumbs 'x 10.0.0.1' 'set -g @b1 "%1%"'
type_keys b Enter
wait_for_output '10.0.0.2' option @b1 || fail "Enter chose hidden match"
open_thumbs 'x 10.0.0.1' 'set -g @b1 "%1%"'
type_keys b Down Enter
wait_for_output '10.0.0.2' option @b1 || fail "Down moved to hidden match"
open_thumbs 'x 10.0.0.1' 'set -g @b1 "%1%"'
type_keys b Up Enter
wait_for_output '10.0.0.1' option @b1 || fail "Up did not move with prefix"

# --- non-printable keys are ignored and do not close the hints ---------------
open_thumbs 'x 10.0.0.1'
type_keys F1
sleep 0.1
covered 'x 10.0.0.1' || fail "F1 removed hints"
type_keys Escape
wait_for_text 'x 10.0.0.1' capture || fail "Escape did not remove hints"

# --- copy mode position indicator is not matched -----------------------------
$TMUX respawn-pane -k -t aaa:0 \
	"printf 'old 172.16.42.99\n'; seq 1 30 | sed 's/^/line /'; cat" ||
	exit 1
wait_for_text 'line 30' capture || fail "copy mode text not shown"
$TMUX copy-mode -t aaa:0 || exit 1
$TMUX send-keys -t aaa:0 -X history-top || exit 1
wait_for_text 'old 172.16.42.99' capture || fail "copy mode top not shown"
clear_buffers
open_thumbs 'old 172.16.42.99'
type_keys a
wait_for_output '172.16.42.99' buffer || fail "position indicator got a hint"
$TMUX send-keys -t aaa:0 -X cancel || exit 1

# --- non-ASCII text next to a path is not included ---------------------------
show 'ああ/usr/binああ\n' '/usr/bin'
clear_buffers
open_thumbs '/usr/bin'
type_keys a
wait_for_output '/usr/bin' buffer || fail "non-ASCII included in path"

# --- percent sequences in matches are not re-expanded -----------------------
show 'go https://example.com/a%%20b%%3Ac%%40d\n' 'https://example.com'
clear_buffers
open_thumbs 'https://example.com'
type_keys a
wait_for_output 'https://example.com/a%20b%3Ac%40d' buffer ||
	fail "percent-encoded URL corrupted"
open_thumbs 'https://example.com' 'set -g @pct "%1%"'
type_keys a
wait_for_output 'https://example.com/a%20b%3Ac%40d' option @pct ||
	fail "percent-encoded URL corrupted in command string"
printf 'display-thumbs -t aaa:0 { set -g @pctb "%%1%%" }\n' |
	$TMUX source-file - || fail "display-thumbs block failed"
wait_until covered 'https://example.com' || fail "no hints for block"
type_keys a
wait_for_output 'https://example.com/a%20b%3Ac%40d' option @pctb ||
	fail "percent-encoded URL corrupted in command block"
show 'tok x%%%%y end\n' 'x%%y'
clear_buffers
open_thumbs 'x%%y' -N -x 'x%%y'
type_keys a
wait_for_output 'x%%y' buffer || fail "x%%y corrupted"

# --- errors -----------------------------------------------------------------
$TMUX display-thumbs -t aaa:0 -a x 2>&1 | grep -F -q 'alphabet too short' ||
	fail "short alphabet accepted"
$TMUX display-thumbs -t aaa:0 -x '(' 2>&1 | grep -F -q 'bad pattern' ||
	fail "bad pattern accepted"

exit 0
