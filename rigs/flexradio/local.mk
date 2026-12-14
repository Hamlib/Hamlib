noinst_LTLIBRARIES += rigs/flexradio/libhamlib-flexradio.la

EXTRA_DIST += rigs/flexradio/FLEXRADIO.md
rigs_flexradio_libhamlib_flexradio_la_SOURCES = \
    rigs/flexradio/flexradio.c rigs/flexradio/flexradio.h \
    rigs/flexradio/sdr1k.c rigs/flexradio/dttsp.c rigs/flexradio/smartsdr.c \
    rigs/flexradio/smartsdr_caps.h rigs/flexradio/smartsdr_priv.h \
    rigs/flexradio/smartsdr_conf.c rigs/flexradio/smartsdr_conf.h \
    rigs/flexradio/smartsdr_level.c rigs/flexradio/smartsdr_level.h \
    rigs/flexradio/smartsdr_props.c rigs/flexradio/smartsdr_props.h \
    rigs/flexradio/smartsdr_rig.c rigs/flexradio/smartsdr_rig.h \
    rigs/flexradio/smartsdr_session.c rigs/flexradio/smartsdr_session.h \
    rigs/flexradio/smartsdr_slice.c rigs/flexradio/smartsdr_slice.h \
    rigs/flexradio/smartsdr_stream.c rigs/flexradio/smartsdr_stream.h \
    rigs/flexradio/smartsdr_vita.c rigs/flexradio/smartsdr_vita.h
rigs_flexradio_libhamlib_flexradio_la_CPPFLAGS = \
    -I$(top_builddir)/rigs/flexradio -I$(top_srcdir)/rigs/flexradio $(AM_CPPFLAGS)
