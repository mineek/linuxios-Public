MOC = $(shell pkg-config --variable=libexecdir Qt6Core)/moc
PLUGINS = $(DESTDIR)$(shell qmake6 -query QT_INSTALL_PLUGINS)/generic

liblinuxios.so: touch.cpp touch.json
	$(MOC) $(shell pkg-config --cflags Qt6Gui) touch.cpp -o touch.moc
	$(CXX) -std=c++17 -O2 -fPIC -shared -Wall $(shell pkg-config --cflags Qt6Gui) touch.cpp -o $@ -Wl,--build-id -Wl,-z,max-page-size=16384 $(shell pkg-config --libs Qt6Gui)
	strip $@
install: liblinuxios.so
	install -D -m 644 $< $(PLUGINS)/$<
