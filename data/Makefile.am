## Process this file with automake to generate Makefile.in

include $(GLIB_MAKEFILE)

if HAVE_SYSTEMD
systemdsystemunit_DATA = \
	intel_lpmd.service

intel_lpmd.service: intel_lpmd.service.in
	@$(edit) $< >$@

servicedir = $(datadir)/dbus-1/system-services
service_in_files = org.freedesktop.intel_lpmd.service.in
service_DATA = $(service_in_files:.service.in=.service)

$(service_DATA): $(service_in_files) Makefile
	@$(edit) $< >$@
endif

edit = sed \
	-e 's|@bindir[@]|$(bindir)|g' \
	-e 's|@sbindir[@]|$(sbindir)|g' \
	-e 's|@sysconfdir[@]|$(sysconfdir)|g' \
	-e 's|@localstatedir[@]|$(localstatedir)|g'

dbusservicedir = $(DBUS_SYS_DIR)
dbusservice_DATA = org.freedesktop.intel_lpmd.conf

autostartdir = $(sysconfdir)/xdg/autostart
autostart_DATA = intel_lpmd_focus_helper.desktop

intel_lpmd_focus_helper.desktop: intel_lpmd_focus_helper.desktop.in Makefile
	@$(edit) $< >$@

lpmd_configdir = $(lpmd_confdir)
lpmd_config_DATA = \
	  intel_lpmd_config.xml \
	  intel_lpmd_config_F18_M1.xml \
	  intel_lpmd_config_F6_M170.xml \
	  intel_lpmd_config_F6_M181.xml \
	  intel_lpmd_config_F6_M189.xml \
	  intel_lpmd_config_F6_M197.xml \
	  intel_lpmd_config_F6_M204.xml \
	  intel_lpmd_config_F6_M213.xml \
	  process_cpuset.xml \
	  process_cpuset_user.xml \
	  slice.xml

EXTRA_DIST = \
	intel_lpmd_focus_helper.desktop.in \
	intel_lpmd.service.in \
	org.freedesktop.intel_lpmd.service.in \
	$(dbusservice_DATA)

CLEANFILES = intel_lpmd.service org.freedesktop.intel_lpmd.service $(autostart_DATA)
