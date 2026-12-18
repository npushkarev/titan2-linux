// SPDX-License-Identifier: GPL-2.0-only
/*
 * For the host test. With an address: Lomiri's com.lomiri.Shell on the session bus. With "keep": a
 * client on the system bus that holds a keepDisplayOn request until a line on stdin says what to do.
 */
#include <stdio.h>
#include <string.h>
#include <systemd/sd-bus.h>

static int request_shutdown(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)data;
	(void)error;
	puts("RequestShutdown");
	fflush(stdout);
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("RequestShutdown", "", "", request_shutdown, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END,
};

static int keep(void)
{
	sd_bus_message *reply = NULL;
	sd_bus *bus = NULL;
	char line[32];
	int id;

	if (sd_bus_open_system(&bus) < 0 ||
	    sd_bus_call_method(bus, "com.canonical.Unity.Screen", "/com/canonical/Unity/Screen",
			       "com.canonical.Unity.Screen", "keepDisplayOn", NULL, &reply, "") < 0 ||
	    sd_bus_message_read(reply, "i", &id) < 0)
		return 1;
	printf("kept %d\n", id);
	fflush(stdout);
	/* "remove": ask for it to end. End of input: leave, and the daemon must notice. */
	if (fgets(line, sizeof(line), stdin) && !strncmp(line, "remove", 6)) {
		sd_bus_call_method(bus, "com.canonical.Unity.Screen", "/com/canonical/Unity/Screen",
				   "com.canonical.Unity.Screen", "removeDisplayOnRequest", NULL, NULL,
				   "i", id);
		puts("removed");
		fflush(stdout);
		while (fgets(line, sizeof(line), stdin))
			;
	}
	return 0;
}

int main(int argc, char **argv)
{
	sd_bus *bus = NULL;

	if (argc == 2 && !strcmp(argv[1], "keep"))
		return keep();
	if (argc != 2 || sd_bus_new(&bus) < 0 || sd_bus_set_address(bus, argv[1]) < 0 ||
	    sd_bus_set_bus_client(bus, 1) < 0 || sd_bus_start(bus) < 0 ||
	    sd_bus_add_object_vtable(bus, NULL, "/com/lomiri/Shell/Session",
				     "com.lomiri.Shell.Session", vtable, NULL) < 0 ||
	    sd_bus_request_name(bus, "com.lomiri.Shell", 0) < 0)
		return 1;
	puts("ready");
	fflush(stdout);
	for (;;) {
		int r = sd_bus_process(bus, NULL);

		if (r < 0)
			return 1;
		if (!r)
			sd_bus_wait(bus, UINT64_MAX);
	}
}
