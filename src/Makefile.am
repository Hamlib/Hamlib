AM_CFLAGS += $(LIBUSB_CFLAGS) $(SAMPLERATE_CFLAGS)

BUILT_SOURCES = hamlibdatetime.h

DISTCLEANFILES = hamlibdatetime.h

# The Windows DLL link emits libhamlib.def (WINLDFLAGS --output-def);
# remove it so distcleancheck passes on MinGW builds.
CLEANFILES = libhamlib.def

RIGSRC = hamlibdatetime.h rig.c serial.c serial.h misc.c misc.h register.c register.h event.c \
	event.h cal.c cal.h conf.c tones.c tones.h rotator.c locator.c rot_reg.c \
	rot_conf.c rot_conf.h rot_settings.c rot_ext.c iofunc.c iofunc.h ext.c \
   	mem.c settings.c parallel.c parallel.h usb_port.c usb_port.h debug.c \
   	network.c network.h cm108.c cm108.h gpio.c gpio.h idx_builtin.h token.h \
   	par_nt.h microham.c microham.h amplifier.c amp_reg.c amp_conf.c \
   	amp_conf.h amp_settings.c amp_ext.c \
   	sleep.c sleep.h sprintflst.c \
   	sprintflst.h cache.c cache.h snapshot_data.c snapshot_data.h fifo.c fifo.h \
	serial_cfg_params.h mutex.h rig_internal.h \
	stream.c stream.h stream_ringbuf.c stream_ringbuf.h \
	stream_anchor.c stream_anchor.h stream_account.c stream_account.h \
	stream_convert.c stream_convert.h \
	stream_codec.c stream_codec.h \
	stream_proto.c stream_proto.h stream_time.c stream_time.h \
	stream_net.c stream_net.h \
	stream_reorder.c stream_reorder.h stream_tx_lead.h \
	rigctl_protocol.c rigctl_protocol.h \
	gps.c gps.h gps_nmea.c gps_nmea.h gps_gpsd.c gps_gpsd.h \
	gps_feed.c gps_feed.h gps_text.h gps_time.h gps_clock.c gps_clock.h \
	gps_utc.c gps_priv.h

if VERSIONDLL
RIGSRC +=	\
	version_dll.rc
endif

lib_LTLIBRARIES = libhamlib.la
libhamlib_la_SOURCES = $(RIGSRC) $(VERSIONDLL)
libhamlib_la_LDFLAGS = $(WINLDFLAGS) $(OSXLDFLAGS) -no-undefined -version-info $(ABI_VERSION):$(ABI_REVISION):$(ABI_AGE)

libhamlib_la_LIBADD = $(top_builddir)/lib/libmisc.la $(top_builddir)/security/libsecurity.la \
	$(BACKENDEPS) $(RIG_BACKENDEPS) $(ROT_BACKENDEPS) $(AMP_BACKENDEPS) $(NET_LIBS) $(MATH_LIBS) $(LIBUSB_LIBS) $(INDI_LIBS) $(SAMPLERATE_LIBS)

libhamlib_la_DEPENDENCIES = $(top_builddir)/lib/libmisc.la $(top_builddir)/security/libsecurity.la $(BACKENDEPS) $(RIG_BACKENDEPS) $(ROT_BACKENDEPS) $(AMP_BACKENDEPS) 

EXTRA_DIST = hamlibdatetime.h.in band_changed.c

BACKEND_ARCHIVES = $(BACKENDEPS) $(RIG_BACKENDEPS) $(ROT_BACKENDEPS) $(AMP_BACKENDEPS)

.PHONY: update-backend-libraries
update-backend-libraries:
	$(MAKE) -C $(top_builddir) backend-libraries

# Normal prerequisites refresh archive timestamps before the link decision.
$(BACKEND_ARCHIVES): update-backend-libraries
	@test -f "$@"

$(top_builddir)/lib/libmisc.la $(top_builddir)/security/libsecurity.la:
	$(MAKE) -C $(@D) $(@F)

# If we have  a .git directory then we will  generate the hamlibdate.h
# file and  replace it if it  is different. Fall  back to a copy  of a
# generic hamlibdatetime.h.in in the source tree. Build looks in build
# directory  before  the  source directory  for  the  hamlibdatetime.h
# header.
hamlibdatetime.h: FORCE
	${AM_V_at}if test -x $(top_srcdir)/.git ; then \
		echo "/* This date time is from the last non-merge commit to Hamlib. */" > $(builddir)/$(@F).tmp ;\
		echo "#define HAMLIBDATETIME "\"$$(TZ=UTC git --git-dir=$(top_srcdir)/.git log --no-merges --date='format-local:%Y-%m-%dT%H:%M:%SZ SHA=' --format='%cd' -n 1)$$(git --git-dir=$(top_srcdir)/.git log --no-merges -n 1 --format='%h')\" >> $(builddir)/$(@F).tmp ;\
		if ! diff -qN $(builddir)/$(@F).tmp $(builddir)/$(@F) ; then { echo "Generating SCS header \"$(builddir)/$(@F)\"" ; mv -f $(builddir)/$(@F).tmp $(builddir)/$(@F) ; } fi ;\
		rm -f $(builddir)/$(@F).tmp ;\
		touch -c $(top_srcdir)/src/version_dll.rc ;\
	else \
		test -f $(srcdir)/$(@F) || cp $(srcdir)/$(@F).in $(srcdir)/$(@F) ;\
	fi

snapshot_data.o rig.o: hamlibdatetime.h

RCCOMPILE = $(RC) $(DEFS) $(DEFAULT_INCLUDES) $(INCLUDES) $(AM_CPPFLAGS) $(CPPFLAGS)

LTRCCOMPILE = $(LIBTOOL) --mode=compile --tag=RC $(RCCOMPILE)

.rc.lo:
	$(LTRCCOMPILE) -i "$<" -o "$@"

.rc.o:
	$(RCCOMPILE) -O coff -i "$<" -o "$@"

.mc.rc:
	$(WINDMC) "$<"

#version.la: version.rc
#	windres $(srcdir)/version.rc -o $(builddir)/version.o

FORCE:

# If we are making a  distribution out-of-source and we have generated
# a  hamlibdatetime.h; then  copy it  to  the tests  directory of  the
# source  tarball  so  that  downstream builds  pick  up  the  version
# information we know about.
dist-hook:
	test ./ -ef $(srcdir)/ || test ! -f hamlibdatetime.h || cp -f hamlibdatetime.h $(srcdir)/
