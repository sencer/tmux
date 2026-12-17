/* $OpenBSD$ */

/*
 * Copyright 2026 Google LLC
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>

#include <stdlib.h>
#include <string.h>

#include "tmux.h"

/*
 * Display hints for matching text in visible panes.
 */

static enum args_parse_type	cmd_display_thumbs_args_parse(struct args *,
				    u_int, char **);
static enum cmd_retval		cmd_display_thumbs_exec(struct cmd *,
				    struct cmdq_item *);

const struct cmd_entry cmd_display_thumbs_entry = {
	.name = "display-thumbs",
	.description = "Display hints for matching text in visible panes.",
	.alias = "thumbs",

	.args = { "a:mM:NOpP:t:U:x:", 0, 1, cmd_display_thumbs_args_parse },
	.usage = "[-mNOp] [-a alphabet] [-M multi-command] [-P position] "
		 CMD_TARGET_PANE_USAGE " [-U upcase-command] [-x regexp] "
		 "[command]",

	.target = { 't', CMD_FIND_PANE, 0 },

	.flags = CMD_AFTERHOOK,
	.exec = cmd_display_thumbs_exec
};

static enum args_parse_type
cmd_display_thumbs_args_parse(__unused struct args *args, __unused u_int idx,
    __unused char **cause)
{
	return (ARGS_PARSE_COMMANDS_OR_STRING);
}

static enum cmd_retval
cmd_display_thumbs_exec(struct cmd *self, struct cmdq_item *item)
{
	struct args		*args = cmd_get_args(self);
	struct client		*c = cmdq_get_client(item);
	struct cmd_find_state	*target = cmdq_get_target(item);
	struct thumbs_options	 opts;
	struct args_value	*av;
	char			*cause = NULL;
	int			 retval;

	memset(&opts, 0, sizeof opts);
	opts.active_only = args_has(args, 'p');
	opts.multi = args_has(args, 'm');
	opts.no_osc8 = args_has(args, 'O');
	opts.no_default_patterns = args_has(args, 'N');

	opts.alphabet = args_get(args, 'a');
	opts.position = args_get(args, 'P');

	for (av = args_first_value(args, 'x'); av != NULL;
	    av = args_next_value(av)) {
		opts.extra_patterns = xreallocarray(opts.extra_patterns,
		    opts.nextra_patterns + 1, sizeof *opts.extra_patterns);
		opts.extra_patterns[opts.nextra_patterns++] = av->string;
	}

	if (args_count(args) != 0) {
		opts.cmd = args_make_commands_prepare(self, item, 0, NULL, 0,
		    0);
	}

	/*
	 * args_make_commands_prepare uses the default command when the
	 * argument index is past the last argument, so passing args_count
	 * makes a command from the -U and -M values.
	 */
	if (args_has(args, 'U')) {
		opts.upcase_cmd = args_make_commands_prepare(self, item,
		    args_count(args), args_get(args, 'U'), 0, 0);
	}
	if (args_has(args, 'M')) {
		opts.multi_cmd = args_make_commands_prepare(self, item,
		    args_count(args), args_get(args, 'M'), 0, 0);
	}

	retval = thumbs_display(c, target, &opts, &cause);
	free(opts.extra_patterns);
	if (retval != 0) {
		cmdq_error(item, "%s", cause);
		free(cause);
		return (CMD_RETURN_ERROR);
	}
	return (CMD_RETURN_NORMAL);
}
