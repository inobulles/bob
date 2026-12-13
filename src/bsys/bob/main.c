// SPDX-License-Identifier: MIT
// Copyright (c) 2024-2026 Aymeric Wibo

#include <common.h>

#include <alloc.h>
#include <artifact.h>
#include <bsys.h>
#include <build_step.h>
#include <cmd.h>
#include <deps.h>
#include <frugal.h>
#include <fsutil.h>
#include <install.h>
#include <logging.h>
#include <str.h>

#include <class/class.h>
#include <flamingo/flamingo.h>

#include <assert.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUILD_PATH "build.fl"

static bool consistent = false;

static char* src;
static size_t src_size;
static char* abs_build_path; // This has to live until destroy() because flamingo_create() does not copy this into progname.

static flamingo_t flamingo;

static bool identify(void) {
	return access(BUILD_PATH, F_OK) != -1;
}

static int external_fn_cb(flamingo_t* flamingo, flamingo_val_t* callable, void* data, flamingo_arg_list_t* args, flamingo_val_t** rv) {
	char* const name = callable->name;
	size_t const name_size = callable->name_size;

	flamingo_val_t* const owner = callable->owner->owner;

	bool const is_static = owner != NULL && owner->kind == FLAMINGO_VAL_KIND_FN && owner->fn.kind == FLAMINGO_FN_KIND_CLASS;
	bool const is_inst = owner != NULL && owner->kind == FLAMINGO_VAL_KIND_INST;

	for (size_t i = 0; i < sizeof(BOB_CLASSES) / sizeof(BOB_CLASSES[0]); i++) {
		bob_class_t const* const bob_class = BOB_CLASSES[i];

		if (is_static && owner != bob_class->class_val) {
			continue;
		}

		if (is_inst && owner->inst.class != bob_class->class_val) {
			continue;
		}

		bool consumed = false;

		if (bob_class->call(callable, args, rv, &consumed) < 0) {
			return flamingo_raise_error(flamingo, "Something went wrong when calling the '%.*s' external function", (int) name_size, name);
		}

		if (consumed) {
			return 0;
		}
	}

	return flamingo_raise_error(flamingo, "Bob doesn't support the '%.*s' external function call (%zu arguments passed)", (int) name_size, name, args->count);
}

static int class_decl_cb(flamingo_t* flamingo, flamingo_val_t* class, void* data) {
	char* const name = class->name;
	size_t const name_size = class->name_size;
	flamingo_scope_t* const scope = class->fn.scope;

	for (size_t i = 0; i < sizeof(BOB_CLASSES) / sizeof(BOB_CLASSES[0]); i++) {
		bob_class_t* const bob_class = BOB_CLASSES[i];

		if (flamingo_cstrcmp(name, bob_class->name, name_size) != 0) {
			continue;
		}

		bob_class->class_val = class;

		for (size_t j = 0; j < scope->vars_size; j++) {
			flamingo_var_t* const var = &scope->vars[j];

			if (bob_class->populate != NULL) {
				bob_class->populate(var->key, var->key_size, var->val);
			}
		}
	}

	return 0;
}

static int class_inst_cb(flamingo_t* flamingo, flamingo_val_t* inst, void* data, flamingo_arg_list_t* args) {
	flamingo_val_t* const class = inst->inst.class;
	char* const name = class->name;
	size_t const name_size = class->name_size;

	for (size_t i = 0; i < sizeof(BOB_CLASSES) / sizeof(BOB_CLASSES[0]); i++) {
		bob_class_t const* const bob_class = BOB_CLASSES[i];

		if (bob_class->instantiate == NULL) {
			continue;
		}

		if (flamingo_cstrcmp(name, bob_class->name, name_size) != 0) {
			continue;
		}

		if (bob_class->instantiate(inst, args) < 0) {
			return -1;
		}

		break;
	}

	return 0;
}

static int setup(void) {
	int rv = -1;
	consistent = false;

	// Read build file.

	FILE* const f = fopen(BUILD_PATH, "r");

	if (f == NULL) {
		LOG_FATAL("Failed to open build file: %s", BUILD_PATH);
		goto err_fopen;
	}

	struct stat sb;

	if (fstat(fileno(f), &sb) < 0) {
		LOG_FATAL("Failed to stat build file: %s", BUILD_PATH);
		goto err_fstat;
	}

	src_size = sb.st_size;
	src = malloc_c(src_size);

	if (fread(src, 1, src_size, f) != src_size) {
		LOG_FATAL("Failed to read build file: %s", BUILD_PATH);
		goto err_fread;
	}

	// Create Flamingo engine.

	abs_build_path = realerpath(BUILD_PATH);

	if (abs_build_path == NULL) {
		LOG_FATAL("Failed to get absolute path of build file: %s", BUILD_PATH);
		goto err_flamingo_create;
	}

	if (flamingo_create(&flamingo, abs_build_path, src, src_size) < 0) {
		LOG_FATAL("Failed to create Flamingo engine: %s", flamingo_err(&flamingo));
		goto err_flamingo_create;
	}

	flamingo_register_external_fn_cb(&flamingo, external_fn_cb, NULL);
	flamingo_register_class_decl_cb(&flamingo, class_decl_cb, NULL);
	flamingo_register_class_inst_cb(&flamingo, class_inst_cb, NULL);

	if (bootstrap_import_path != NULL) {
		flamingo_add_import_path(&flamingo, (char*) bootstrap_import_path);
	}

	char* import_path = NULL;
	asprintf_c(&import_path, "%s/share/flamingo/import", default_final_install_prefix);

	flamingo_add_import_path(&flamingo, import_path);
	free(import_path);

	// Run build program.

	if (flamingo_run(&flamingo) < 0) {
		LOG_FATAL("Failed to run build program: %s", flamingo_err(&flamingo));
		goto err_flamingo_run;
	}

	// Make sure 'bob.fl' has been imported.

	flamingo_scope_t* const scope = flamingo.env->scope_stack[0];

	for (size_t i = 0; i < scope->vars_size; i++) {
		flamingo_var_t const* const var = &scope->vars[i];

		if (flamingo_cstrcmp(var->key, "__bob_has_been_imported__", var->key_size) == 0) {
			goto found;
		}
	}

	LOG_FATAL("Invalid build file; missing 'bob' import");
	goto err_bad_build_file;

found:

	// Success!

	consistent = true;
	rv = 0;

err_bad_build_file:
err_flamingo_run:

	if (rv != 0) {
		flamingo_destroy(&flamingo);
	}

err_flamingo_create:

	if (rv != 0) {
		free(src);
		free(abs_build_path);
	}

err_fread:
err_fstat:

	fclose(f);

err_fopen:

	return rv;
}

static dep_node_t* dep_tree(size_t path_len, uint64_t* path_hashes, bool* circular) {
	// Find dependencies vector.

	flamingo_scope_t* const scope = flamingo.env->scope_stack[0];
	flamingo_var_t* vec = NULL;

	for (size_t i = 0; i < scope->vars_size; i++) {
		vec = &scope->vars[i];

		if (flamingo_cstrcmp(vec->key, "deps", vec->key_size) != 0) {
			continue;
		}

		if (vec->val->kind != FLAMINGO_VAL_KIND_VEC) {
			LOG_FATAL("Dependencies vector must be a vector.");
			return NULL;
		}

		goto found;
	}

	LOG_FATAL("Dependencies vector was never declared." PLZ_REPORT);
	return NULL;

found:

	// Make sure all elements of the dependencies vector are actual dependencies.

	for (size_t i = 0; i < vec->val->vec.count; i++) {
		flamingo_val_t* const val = vec->val->vec.elems[i];

		if (val->kind != FLAMINGO_VAL_KIND_INST) {
			LOG_FATAL("Dependencies vector element must be a instance of the 'Dep' class.");
			return NULL;
		}

		flamingo_val_t* const class = val->inst.class;

		if (flamingo_cstrcmp(class->name, "Dep", class->name_size) != 0) {
			LOG_FATAL("Dependencies vector element must be a instance of the 'Dep' class (not '%.*s').", (int) class->name_size, class->name);
			return NULL;
		}
	}

	return get_deps_tree(vec->val, path_len, path_hashes, circular);
}

static int build(void) {
	if (setup_install_map(&flamingo) < 0) {
		return -1;
	}

	if (setup_artifact_map(&flamingo) < 0) {
		return -1;
	}

	if (run_build_steps() < 0) {
		return -1;
	}

	return create_artifacts();
}

static int clean(void) {
	char* STR_CLEANUP err = NULL;

	LOG_INFO("Will remove \"%s\". ^C to cancel now.", abs_out_path);
	getchar();

	if (rm(abs_out_path, &err) < 0) {
		LOG_FATAL("Failed to clean output directory (\"%s\"): %s", abs_out_path, err);
		return -1;
	}

	return 0;
}

static int run(int argc, char* argv[]) {
	// Find run vector.

	flamingo_scope_t* const scope = flamingo.env->scope_stack[0];
	flamingo_var_t* vec = NULL;

	cmd_t CMD_CLEANUP cmd = {0};
	cmd_create(&cmd, NULL);

	for (size_t i = 0; i < scope->vars_size; i++) {
		vec = &scope->vars[i];

		if (flamingo_cstrcmp(vec->key, "run", vec->key_size) != 0) {
			continue;
		}

		if (vec->val->kind == FLAMINGO_VAL_KIND_NONE) {
			LOG_FATAL("'bob run' has been disabled (run vector has been set to 'none').");
			return 0;
		}

		if (vec->val->kind != FLAMINGO_VAL_KIND_VEC) {
			LOG_FATAL("Run vector must be a vector.");
			return -1;
		}

		goto found;
	}

	LOG_FATAL("Run vector was never declared." PLZ_REPORT);
	return -1;

found:;

	// Start by adding the arguments in the run vector.

	for (size_t i = 0; i < vec->val->vec.count; i++) {
		flamingo_val_t* const val = vec->val->vec.elems[i];

		if (val->kind != FLAMINGO_VAL_KIND_STR) {
			LOG_FATAL("Run vector element must be a string.");
			return -1;
		}

		cmd_addf(&cmd, "%.*s", (int) val->str.size, val->str.str);
	}

	// Then, add the arguments passed to the Bob frontend.
	// If there is no default runner, just pass the arguments from the frontend onwards.

	cmd_add_argv(&cmd, argc, argv);

	// Make sure there actually is something in the command.

	if (cmd.len == 1) {
		LOG_WARN("Nothing to run.");
		return 0;
	}

	// Finally, actually run the command.

	if (cmd_exec_inplace(&cmd) < 0) {
		LOG_ERROR("Failed to run command.");
		return -1;
	}

	assert(false); // This should never be reached if 'cmd_exec_inplace' succeeds.
	return -1;
}

static void destroy(void) {
	if (!consistent) {
		return;
	}

	free(src);
	flamingo_destroy(&flamingo);
	free(abs_build_path);
}

bsys_t const BSYS_BOB = {
	.name = "Bob",
	.key = "bob",
	.identify = identify,
	.setup = setup,
	.dep_tree = dep_tree,
	.build_deps = deps_build,
	.build = build,
	.install = install_all,
	.clean = clean,
	.run = run,
	.destroy = destroy,
};
