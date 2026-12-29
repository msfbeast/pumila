# SPDX-License-Identifier: MIT
"""Which of macOS's services start on a machine with 1 GB. The labels come from the user's own System volume.

A daemon that starts by itself is off unless kept here. One started on demand stays, unless it belongs to a feature a Pi 3
can't use. Agents are the other way round, a list of what may run: the Dock and Finder start dozens of helpers on demand.
launchd ignores an override for a few protected labels; setup.sh replaces those programs."""

import plistlib
import re
import sys
from pathlib import Path
from xml.parsers.expat import ExpatError

sys.path[:0] = [str(Path(__file__).resolve().parents[2])]
import build_nvme_image as nvme  # noqa: E402
import macos_account as account  # noqa: E402

DAEMONS = set(
    """AppleCredentialManagerDaemon KernelEventAgent MobileFileIntegrity UserEventAgent-System configd
coreservices.launchservicesd diskarbitrationd diskmanagementstartup displaypolicyd distnoted.xpc.daemon dynamic_pager
fseventsd iconservices.iconservicesd kernelmanagerd logd logind mobile.keybagd mobile.usermanagerd opendirectoryd powerd
sandboxd security.cryptexd securityd syslogd vsdbutil watchdogd""".split()
)
AGENTS = set(
    """Dock.agent Finder SystemUIServer.agent MenuBarAgent UserEventAgent-Aqua UserEventAgent-LoginWindow
WindowManager.agent controlcenter distnoted.xpc.agent universalaccessd usernoted wallpaper.agent FileProvider
cfprefsd.xpc.agent lsd pluginkit.pkd FontWorker fontd pboard pbs tccd trustd.agent talagent containermanagerd secinitd secd
iconservices.iconservicesagent coreservices.sharedfilelistd coreservices.uiagent colorsync.useragent
backgroundtaskmanagement.agent xpc.loginitemregisterd usermanagerhelper security.agent csuseragent ctkd usernotificationsd
imklaunchagent TextInputMenuAgent""".split()
)
# Seen running in a session, with nothing to do on a Pi 3
UNUSED_DAEMONS = set(
    """deviceconfigurationd filesystems.fskitd filesystems.userfsd storagekitd revisiond ManagedClient
ManagedClient.enroll ManagedClient.startup corecaptured bootinstalld GSSCred kernelmanager_helper ospredictiond
devicemanagementclient.managedappsd devicemanagementclient.teslad managedappdistributiond ecosystemd
online-auth-agent.xpc logkextloadsd tailspind signpost.signpost_reporter mobileassetd nand_task_scheduler relatived
uninstalld""".split()
)
NEEDED = re.compile(
    "|".join(
        """WindowServer cfprefsd tccd trustd syspolicyd lsd pkd pluginkit launchservices fontd fontworker pbs pboard
coreservicesd sharedfilelist securityd talagent iconservices containermanager runningboard loginwindow SecurityAgent authd
CoreAuthentication colorsync hidd universalaccess notifyd distnoted usermanager secinitd appleevents IOAccel cvmsServ
nsurlsession networkd mDNSResponder filecoordination DesktopServicesHelper coresymbolication spindump sysmond tailspin
activitymonitor""".split()
    ),
    re.I,
)
FEATURES = re.compile(
    "|".join(
        r"""siri assistant intelligence photo cloud suggest biome duet knowledge parsec spotlight metadata\.m
corespeech speech voice dictation weather news stock maps navd routined geod home[de] facetime callservices imagent
identityservices imcore imdpersistence imtransfer remind calaccess calendar contact sharingd rapport airplay blue BTServer
gamed game commerce store(?!d\.x) translat tipsd screentime usagetracking family feedback diagnos ReportCrash ReportMemory
SubmitDiag analytics softwareupdate mobileasset assetsubscription assetcache backup locationd nearby findmy searchparty apsd
wifi airport wireless audio\. audiomxd mediaremote avconference itunes music podcast tvremote watchlist videosubscription
wallpaper PerfPower contextstore triald proactived naturallanguage modelmanager modelcatalog mlhost mlruntime
textunderstanding visualintelligence generative transparency passd applepay nfcd seserviced accessory remoted remotemanag
RemoteDesktop screensharing ScreenReader VoiceOver DwellControl axassets heard chronod liveactivit donotdisturb focus ap\.
adprivacy promoted studentd assessment seeding appleseed betaenroll installcoordination xprotect dasd cmio camera
InstallerProgress DumpPanic fairplay lskdd iomfb peakpower thermal nowplaying quicklook\.ThumbnailsAgent AppSSO PlatformSSO
exchange dataaccess email mail askpermission followup kerberos httpd cups snmp slapd xsan nfs postfix cron biometric
triggered replicat clocksyncd uarp ValidUpdater usbmuxd nehelper nesession symptomsd powerexperienced mobile\.NRD misagent
smbd netbiosd handwriting griddata fpasset corercd""".split()
    ),
    re.I,
)


def daemon_stays(name: str, starts: bool) -> bool:
    if name in UNUSED_DAEMONS:
        return False
    return name in DAEMONS or bool(NEEDED.search(name)) or not (starts or FEATURES.search(name))


def labels(folder: Path):
    """Each job's label, and whether it starts by itself."""
    for file in sorted(folder.glob("*.plist")):
        if not file.exists():  # a link into a cryptex: Safari's and such, which stay on
            continue
        try:
            job = plistlib.loads(file.read_bytes())
        except (ValueError, ExpatError) as e:  # Apple ships one that isn't well-formed
            print(f"{file.name} left as it is: {e}")
            continue
        yield job.get("Label") or file.stem, bool(job.get("RunAtLoad")) or bool(job.get("KeepAlive"))


def switched_off(system: Path) -> tuple[list[str], list[str]]:
    """The daemons and the agents to disable, for the System volume mounted at SYSTEM."""
    daemons, agents = [], []
    for label, starts in labels(system / "System/Library/LaunchDaemons"):
        if not daemon_stays(label.replace("com.apple.", ""), starts):
            daemons.append(label)
    for label, _ in labels(system / "System/Library/LaunchAgents"):
        if label.replace("com.apple.", "") not in AGENTS:
            agents.append(label)
    daemons += [*nvme.IDLE_DAEMONS, *account.SEPLESS_DAEMONS, *nvme.COREAUTH_DAEMONS]
    idle = [*nvme.IDLE_AGENTS, *account.SEPLESS_AGENTS, *nvme.COREAUTH_AGENTS, "com.apple.AccessibilityUIServer"]
    agents += [a for a in idle if a.replace("com.apple.", "") not in AGENTS]
    return list(dict.fromkeys(daemons)), list(dict.fromkeys(agents))
