/* A program for no operating system (built like a kernel), run on Linux through raw system calls. */
#include <xcc/build.h>

void build(struct xcc_build *b)
{
	struct xcc_artifact *k = xcc_kernel(b, "kernel");
	xcc_sources(k, "src");
	xcc_include_dir(k, "src");
	xcc_linker_script(k, "link.ld");
	xcc_install(k);
	struct xcc_step *run = xcc_step(b, "run", "run it");
	xcc_step_run(run, k, NULL);
	xcc_step_command(run, (const char *[]){ "sh", "-c", "echo command ran", NULL });
}
