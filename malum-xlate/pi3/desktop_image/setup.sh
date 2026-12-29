# SPDX-License-Identifier: MIT
# create.py runs this once inside macOS, as root in single-user mode, because a Mac can't set owners without sudo.
# Ends with SETUP-OK. create.py fills in the name and the GUID and writes the lists "unreadable" and "owners".
# Never run it on a Mac. It stops at once unless it finds create.py's package.
W=/System/Volumes/Preboot/setup; D=/System/Volumes/Data; T=/System/Library/Templates/Data
G=$D/private/var/db/dslocal/nodes/Default/groups
die() { echo "SETUP-FAILED: $*"; exit 1; }
[ "$(sysctl -n kern.singleuser)" = 1 ] && [ -f $W/owners ] && [ -d $W/overlay ] || die "not the disk that create.py made"
copy() { cp -Rp "$1" "$2" 2>&1 | grep -v 'chflags\|not permitted'; [ -e "$2" ] || die "copy $2"; }
mount -uw / || die remount
mount | grep -q "on $D " || mount -t apfs /dev/$(mount | sed -n 's,^/dev/\(disk[0-9]*\)s[0-9]* on / .*,\1,p')s2 $D || die data

echo "@@ owners and modes of Data, from Apple's template"
while IFS= read -r p; do rm -rf "${D:?}/${p:?}"; copy "$T/$p" "$D/$p"; done < $W/unreadable
mtree -c -k type,uid,gid,mode,link -p $T > $W/spec || die spec
mtree -U -p $D < $W/spec > /dev/null
# mtree leaves symbolic links alone. Not "find $D": that walks into the system through its firmlinks
(cd $T && find . -type l -print0) | (cd $D && xargs -0 chown -h 0:0)
chown 0:0 $D/System $D/usr/share $D/mnt $D/.TemporaryItems

echo "@@ the account"
for g in admin staff; do F=$G/$g.plist
  for k in users groupmembers; do plutil -extract $k raw $F >/dev/null 2>&1 || plutil -insert $k -array $F || die "$g $k"; done
  plutil -insert users -string @NAME@ -append $F && plutil -insert groupmembers -string @GUID@ -append $F || die "$g"
done
copy "$T/Library/User Template/Non_localized" $D/Users/@NAME@
cp -R $W/overlay/. $D/ || die overlay
chown -R 501:20 $D/Users/@NAME@; chmod 750 $D/Users/@NAME@
(cd $W/overlay; find . -type d) | grep -v '^./Users' | while read -r d; do [ -e "$T/$d" ] || chown 0:0 "$D/$d"; done
mtree -U -p $D < $W/spec > /dev/null
while read -r o m f; do chown $o "$D/$f" && chmod $m "$D/$f" || die "owner of $f"; done < $W/owners || exit 1
mtree -p $D < $W/spec > $W/check 2>/dev/null
echo "@@ different: $(grep -c changed $W/check) missing: $(grep -c missing $W/check)"; grep -A4 'changed\|missing' $W/check | head -20

echo "@@ graphics and wallpaper"
E=/System/Library/Extensions/MalumV3DMetal.bundle
[ ! -e $E ] && cp -R $W/MalumV3DMetal.bundle $E && chown -R 0:0 $E && chmod -R go-w $E || die plug-in
P=/System/Library/Wallpapers/.default/MalumSmall.jpg
cp $W/MalumSmall.jpg $P && chown 0:0 $P && chmod 644 $P || die picture

echo "@@ programs that launchd starts whatever its settings say"
stub() { [ -e "$1.orig" ] || { mv "$1" "$1.orig" && cp "$2" "$1" && chown 0:0 "$1" && chmod 755 "$1"; } || die "stub $1"; }
printf '#!/bin/sh\nexec /bin/sleep 600\n' > $W/idle.sh  # one that ends at once is started again and again
stub /usr/libexec/cc_fips_test /usr/bin/true  # the translated kernel can't pass it, and launchd panics on that
stub /usr/libexec/DumpPanic $W/start.sh
stub "/System/Library/CoreServices/Setup Assistant.app/Contents/MacOS/Setup Assistant" /usr/bin/true
stub /System/Library/PrivateFrameworks/CoreAnalytics.framework/Support/analyticsd $W/idle.sh
stub /System/Library/PrivateFrameworks/MobileSoftwareUpdate.framework/Support/softwareupdated $W/idle.sh
stub /usr/libexec/logd_helper $W/idle.sh

echo "@@ apps and extensions"
# off FOLDER TO KEEP...: moves everything else out of the way. rules.py leaves these folders out of the small image
off() { d=$1; to=$2; shift 2; mkdir -p "$to" || die "$to"
  for f in "$d"/*; do n=${f##*/}; keep=0; for k in "$@"; do [ "$n" = "$k" ] && keep=1; done; [ $keep = 1 ] || mv "$f" "$to/" || die "move $f"; done
  echo "$d: kept $(ls "$d" | wc -l), set aside $(ls "$to" | wc -l)"; }
A=/System/Applications
off $A $A.off Utilities 'System Settings.app' Calculator.app TextEdit.app Preview.app Chess.app Stickies.app
off $A/Utilities /System/Library/Utilities.off Terminal.app 'Activity Monitor.app' 'System Information.app' Console.app
X=/System/Library/ExtensionKit
off $X/Extensions $X/Off Appearance.appex AppearanceIntentsExtension.appex ControlCenterSettings.appex \
  ControlCenterSettingsIntents.appex DesktopSettings.appex DesktopSettingsIntents.appex LoginItems.appex \
  LoginItemsIntentsExtension.appex Wallpaper.appex WallpaperImageExtension.appex WallpaperSettingsIntents.appex

# At the first login DockUpdater.bundle adds the apps on this list to the Dock. None of them is on this disk any more
L=/System/Library/CoreServices/Dock.app/Contents/Resources/com.apple.dockfixup.plist
plutil -replace add-app -json '[]' $L && chown 0:0 $L && chmod 644 $L || die "the Dock's list"

echo "@@ languages other than English"
strip() { find -x "$1" -type d \( -name en.lproj -o -name Base.lproj -o -name English.lproj \) -prune -o \
  -type d -name '*.lproj' \( -path '*.app/*' -o -path '*.appex/*' \) -prune -exec rm -rf {} + 2>/dev/null; }
for d in CoreServices ExtensionKit PrivateFrameworks Frameworks 'Input Methods' Templates; do strip "/System/Library/$d" & done
strip /System/iOSSupport & strip $A & wait

rm -rf /System/Volumes/Preboot/setup || die "remove the package"  # it holds the account's password
sync; sync; echo SETUP-OK
