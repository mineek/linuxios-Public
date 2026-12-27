CFLAGS = -D_GNU_SOURCE -O2 -g0 -Wall -Wno-unused-parameter -fPIC -fvisibility=hidden
LIB = /usr/lib/linuxios/libvulkan_linuxios.so
$(notdir $(LIB)): icd.c wsi.c wsi.h vk_calls.inc
	$(CC) $(CFLAGS) icd.c wsi.c -shared -o $@ -Wl,--build-id -Wl,-z,max-page-size=16384 -Wl,-z,defs -lwayland-client -lxcb
linuxios_icd.json:
	echo '{"file_format_version": "1.0.1", "ICD": {"library_path": "$(LIB)", "api_version": "1.4.0"}}' > $@
install: $(notdir $(LIB)) linuxios_icd.json
	install -D $(notdir $(LIB)) $(DESTDIR)$(LIB)
	install -D -m 644 linuxios_icd.json $(DESTDIR)/usr/share/vulkan/icd.d/linuxios_icd.json
