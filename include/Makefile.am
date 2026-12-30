noinst_HEADERS = bandplan.h num_stdio.h

nobase_include_HEADERS = hamlib/rig.h hamlib/riglist.h hamlib/rig_dll.h \
		hamlib/rotator.h hamlib/rotlist.h hamlib/rigclass.h \
		hamlib/rotclass.h hamlib/amplifier.h hamlib/amplist.h \
		hamlib/ampclass.h hamlib/multicast.h hamlib/port.h \
		hamlib/amp_state.h hamlib/rig_state.h hamlib/rot_state.h

check-local:
	@for header in hamlib/rig_state.h hamlib/port.h; do \
		printf '#include <%s>\n' "$$header" | \
			$(CC) -I"$(srcdir)" $(CPPFLAGS) $(CFLAGS) -x c -fsyntax-only - || exit 1; \
	done
