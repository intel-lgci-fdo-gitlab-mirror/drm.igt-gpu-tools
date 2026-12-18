// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Google LLC
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "igt_core.h"
#include "igt_tests_common.h"

static double expected_timeout;

__noreturn static void check_timeout(void)
{
	char test[] = "igt_detect_timeout";
	char *argv_run = test;
	int argc = 1;

	igt_simple_init(argc, &argv_run);
	internal_assert(igt_default_display_detect_timeout() == expected_timeout);
	igt_exit();
}

static void write_rc_file(const char *path, const char *content)
{
	FILE *f = fopen(path, "w");

	internal_assert(f);
	internal_assert(fputs(content, f) >= 0);
	internal_assert(fclose(f) == 0);
}

static int run_case(const char *path, const char *content, double expected)
{
	int status;

	if (content)
		write_rc_file(path, content);

	internal_assert(setenv("IGT_CONFIG_PATH", path, 1) == 0);
	expected_timeout = expected;
	status = do_fork(check_timeout);

	if (content)
		internal_assert(unlink(path) == 0);

	return status;
}

int main(int argc, char **argv)
{
	char tmpdir[] = "/tmp/igt_detect_timeout_XXXXXX";
	char rc_path[sizeof(tmpdir) + sizeof("/igtrc")];
	int status_missing, status_empty, status_custom, status_invalid;
	int status_neg, status_nan, status_inf;

	/* Before igt_simple_init() has read any .igtrc. */
	internal_assert(igt_default_display_detect_timeout() ==
			DEFAULT_DETECT_TIMEOUT);

	internal_assert(mkdtemp(tmpdir));
	snprintf(rc_path, sizeof(rc_path), "%s/igtrc", tmpdir);

	status_missing = run_case(rc_path, NULL, DEFAULT_DETECT_TIMEOUT);
	status_empty = run_case(rc_path, "", DEFAULT_DETECT_TIMEOUT);
	status_custom = run_case(rc_path, "[DUT]\nDisplayDetectTimeout=7.5\n", 7.5);
	status_invalid = run_case(rc_path, "[DUT]\nDisplayDetectTimeout=invalid\n",
				  DEFAULT_DETECT_TIMEOUT);
	status_neg = run_case(rc_path, "[DUT]\nDisplayDetectTimeout=-1.0\n",
			      DEFAULT_DETECT_TIMEOUT);
	status_nan = run_case(rc_path, "[DUT]\nDisplayDetectTimeout=nan\n",
			      DEFAULT_DETECT_TIMEOUT);
	status_inf = run_case(rc_path, "[DUT]\nDisplayDetectTimeout=inf\n",
			      DEFAULT_DETECT_TIMEOUT);

	internal_assert(rmdir(tmpdir) == 0);

	internal_assert_wexited(status_missing, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_empty, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_custom, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_invalid, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_neg, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_nan, IGT_EXIT_SUCCESS);
	internal_assert_wexited(status_inf, IGT_EXIT_SUCCESS);

	return 0;
}
