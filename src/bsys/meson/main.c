// SPDX-License-Identifier: MIT
// Copyright (c) 2024-2026 Aymeric Wibo

#include <common.h>

#include <alloc.h>
#include <bsys.h>
#include <cmd.h>
#include <fsutil.h>
#include <logging.h>
#include <str.h>

#include <stdio.h>
#include <unistd.h>

#define BUILD_PATH "meson.build"

static bool identify(void) {
	return access(BUILD_PATH, F_OK) != -1;
}

static int setup(void) {
	if (!cmd_exists("meson")) {
		LOG_FATAL("Couldn't find 'meson' executable in PATH. Meson is something you must install separately.");
		return -1;
	}

	if (!cmd_exists("ninja")) {
		LOG_FATAL("Couldn't find 'ninja' executable in PATH. Ninja is something you must install separately, and is necessary for the Meson BSYS.");
		return -1;
	}

	return 0;
}

static int configure(bool force_regen) {
	// Check if already configured (this is the same check mesonbuild/msetup.py does).

	char* STR_CLEANUP coredata_path = NULL;
	asprintf_c(&coredata_path, "%s/meson-private/coredata.dat", bsys_out_path);
	bool const configured = access(coredata_path, F_OK) != -1;

	// If not yet configured or doing force regen, run setup.
	// Otherwise, just do configure (if config options change this will automatically reconfigure).

	cmd_t CMD_CLEANUP cmd = {0};

	if (!configured || force_regen) {
		cmd_create(&cmd, "meson", "setup", NULL);

		if (force_regen) {
			cmd_add(&cmd, "--reconfigure");
		}

		cmd_add(&cmd, bsys_out_path);
	}

	else {
		cmd_create(&cmd, "meson", "configure", bsys_out_path, NULL);
	}

	// Add all our config options.

	cmd_addf(&cmd, "-Dprefix=%s", install_prefix);

	// Meson sometimes defaults to some other directories (e.g. 'lib/<triple>'), so just force it to lib.
	// Not really necessary for Bob anyway because we already segregate prefixes per OS/architecture.

	cmd_add(&cmd, "-Dlibdir=lib");

	for (size_t i = 0; i < dep_config_count; i++) {
		cmd_addf(&cmd, "-D%s=%s", dep_config_keys[i], dep_config_vals[i]);
	}

	// Run!

	cmd_set_redirect(&cmd, CMD_NO_REDIRECT, CMD_NO_FORCE_REDIRECT);
	return cmd_exec(&cmd);
}

static int build(void) {
	LOG_INFO("Meson configure...");

	if (configure(false) < 0) {
		LOG_FATAL("Meson configure failed.");
		return -1;
	}

	LOG_INFO("Ninja build...");

	cmd_t CMD_CLEANUP cmd = {0};
	cmd_free(&cmd);
	cmd_create(&cmd, "ninja", "-C", bsys_out_path, NULL);
	cmd_set_redirect(&cmd, CMD_NO_REDIRECT, CMD_NO_FORCE_REDIRECT);

	if (cmd_exec(&cmd) < 0) {
		LOG_FATAL("Ninja build failed.");
		return -1;
	}

	else {
		LOG_SUCCESS("Ninja build succeeded.");
	}

	return 0;
}

static int install(void) {
	LOG_SUCCESS("Ninja install...");

	cmd_t CMD_CLEANUP cmd = {0};
	cmd_create(&cmd, "ninja", "-C", bsys_out_path, "install", NULL);
	cmd_set_redirect(&cmd, CMD_REDIRECT, CMD_FORCE_REDIRECT);

	int rv = cmd_exec(&cmd);

	// If Ninja suggests we reconfigure directory, do that.
	// This can happen e.g. if there's a big Meson version change.

	if (strstr(cmd.out_buf, "Consider reconfiguring the directory") != NULL) {
		LOG_INFO("Try to reconfigure the Meson build directory...");

		if (configure(true) < 0) {
			LOG_FATAL("Meson reconfigure failed.");
			return -1;
		}

		// Retry Ninja install.

		cmd_set_redirect(&cmd, CMD_NO_REDIRECT, CMD_NO_FORCE_REDIRECT);
		rv = cmd_exec(&cmd);
	}

	if (rv < 0) {
		LOG_FATAL("Ninja install failed.");
		return -1;
	}

	else {
		LOG_SUCCESS("Ninja install succeeded.");
	}

	return 0;
}

bsys_t const BSYS_MESON = {
	.name = "Meson",
	.key = "meson",
	.identify = identify,
	.setup = setup,
	.build = build,
	.install = install,
	.supports_config = true,
};
