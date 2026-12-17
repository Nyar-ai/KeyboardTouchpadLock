CXX = x86_64-w64-mingw32-g++
WINDRES = x86_64-w64-mingw32-windres
CXXFLAGS = -std=c++17 -O2 -Wall -Wextra -municode -DUNICODE -D_UNICODE
LDFLAGS = -static -static-libgcc -static-libstdc++ -mwindows
LIBS = -luser32 -lgdi32 -lgdiplus -lshell32 -lcomctl32 -ladvapi32 -lole32 -lcfgmgr32 -loleaut32

SRC = src/main.cpp
RES_RC = res/app.rc
RES_OBJ = res/app_res.o
OUT = KeyboardTouchpadLock.exe

.PHONY: all clean

all: $(OUT)

$(RES_OBJ): $(RES_RC) res/app.ico res/resource.h res/app.manifest
	$(WINDRES) -I res -o $@ $(RES_RC)

$(OUT): $(SRC) $(RES_OBJ)
	$(CXX) $(CXXFLAGS) -o $@ $(SRC) $(RES_OBJ) $(LDFLAGS) $(LIBS)

clean:
	rm -f $(OUT) $(RES_OBJ)
