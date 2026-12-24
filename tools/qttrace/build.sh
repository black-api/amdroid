#!/bin/sh
# Build the Qt interposer variants (Qt6 and Qt5 when headers exist).
# Each links its own Qt major: LD_PRELOAD symbol resolution would
# otherwise bind the wrong major's QMetaObject::connect.
set -e
cd "$(dirname "$0")"
# Version scripts define the connect/activate symbols under the Qt
# major's version node: app binaries reference them as @@Qt_5/Qt_6,
# and unversioned preload definitions do not satisfy versioned refs
# (the hook silently never fires -- that cost us 119/120 connections).
if pkg-config --exists Qt6Widgets 2>/dev/null; then
    g++ -shared -fPIC -O2 -Wall -o libqtrace.so qtrace.cpp -ldl \
        -Wl,--version-script=qt6.ver \
        $(pkg-config --cflags --libs Qt6Widgets)
    echo "built libqtrace.so (Qt6)"
fi
if pkg-config --exists Qt5Widgets 2>/dev/null; then
    g++ -shared -fPIC -O2 -Wall -o libqtrace5.so qtrace.cpp -ldl \
        -Wl,--version-script=qt5.ver \
        $(pkg-config --cflags --libs Qt5Widgets)
    echo "built libqtrace5.so (Qt5)"
fi
