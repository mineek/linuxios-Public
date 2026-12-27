QT = Qt6Quick Qt6QuickControls2 Qt6Qml Qt6Gui Qt6Core
MOC = /usr/lib/qt6/libexec/moc
RCC = /usr/lib/qt6/libexec/rcc
CXXFLAGS = -O2 -std=c++20 -Wall -fPIC -I. $(shell pkg-config --cflags $(QT))

setup: main.cpp main.moc resources.cpp
	$(CXX) $(CXXFLAGS) main.cpp resources.cpp -o $@ -pie -Wl,--build-id $(shell pkg-config --libs $(QT))
main.moc: main.cpp
	$(MOC) $< -o $@
resources.cpp: setup.qrc Main.qml
	$(RCC) setup.qrc -o $@
install: setup
	install -D setup $(DESTDIR)/usr/lib/linuxios/setup
