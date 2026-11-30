#!/bin/sh

set -x

STRIP=$1
TOPSRCDIR=$2
ZIPKIND=$3

EXECUTABLES="1oom_classic_sdl2 1oom_cmdline 1oom_gfxconv 1oom_lbxedit 1oom_pbxdump 1oom_pbxmake 1oom_saveconv"

for i in $EXECUTABLES
do
    if [ ! -e src/$i ]
    then
        echo Error: file $i not found, do a \"make\" first
        exit 1
    fi
done

if [ -e $TOPSRCDIR/.git ]
    then
    VERSIONSTR=`git -C $TOPSRCDIR describe --tags`
else
    VERSIONSTR=vUnknown
fi

PACKAGESTR=MasterOfOrion
BINDISTDIR=$PACKAGESTR.app

mkdir -p "$BINDISTDIR/Contents/MacOS"
mkdir -p "$BINDISTDIR/Contents/Resources/data"
mkdir -p "$BINDISTDIR/Contents/doc"

echo "$PACKAGESTR" > "$BINDISTDIR/1version.txt"

for i in $EXECUTABLES
do
    cp src/$i "$BINDISTDIR/Contents/MacOS/$i"
    $STRIP "$BINDISTDIR/Content/MacOS/$i"
done

for p in pbxin format list usage
do
    for i in "$TOPSRCDIR"/doc/$p*.txt
    do
        FNAME=${i#$TOPSRCDIR/doc/}
        cp $i "$BINDISTDIR"/Contents/doc/${FNAME/$p\_/}
    done
done

cp src/os/unix/darwin/resources/Info.plist "$BINDISTDIR/Contents/Info.plist"
cp $TOPSRCDIR/src/os/unix/darwin/resources/1oom.sh "$BINDISTDIR/Contents/MacOS/1oom.sh"
cp $TOPSRCDIR/src/os/unix/darwin/resources/1oom.icns "$BINDISTDIR/Contents/Resources/1oom.icns"
rm -f "$BINDISTDIR"/Contents/MacOS/*.dylib
dylibbundler -cd -b -x "$BINDISTDIR/Contents/MacOS/1oom_classic_sdl2" -d "$BINDISTDIR/Contents/MacOS/" -p '@executable_path/'

cp "$TOPSRCDIR/README.md" "$BINDISTDIR/Contents/Resources/1README.txt"
cp "$TOPSRCDIR/COPYING" "$BINDISTDIR/Contents/Resources/1COPYING.txt"

