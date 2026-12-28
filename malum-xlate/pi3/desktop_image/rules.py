# SPDX-License-Identifier: MIT
"""What the 12 GiB desktop image does without. drop(volume, path, size) gives the reason, or None to keep the file.

CoreServices/RawCamera.bundle and Library/Video stay: without them the wallpaper program finds no way to load a picture
and the desktop stays black."""

import os, re

TREES = {  # whole folders, on the System volume
    "System/Applications.off": "apps already switched off",
    "System/Library/Utilities.off": "apps already switched off",
    "System/Library/Templates/Data": "template of the Data volume, already filled in",
    "System/Library/ExtensionKit/Off": "extensions already switched off",
    "System/Library/ExtensionKit/Extensions.off": "extensions already switched off",
    "System/Library/Kernels": "other Macs' kernels; ours is loaded from outside",
    "System/Library/Assistant": "Siri",
    "System/Library/SpeechBase": "speech",
    "System/Library/Isp": "camera",
    "System/Library/ImagingNetworks": "AI models",
    "System/Library/FlowTools": "Siri",
    "System/Library/Siri": "Siri",
    "System/Library/ScreenReader": "VoiceOver voices",
    "System/Library/Photos": "Photos",
    "System/Library/Perl": "Perl",
    "System/Library/Tcl": "Tcl",
    "System/Library/CoreImage/CIInpainting.cifilter": "AI model",
    "System/Library/QuickLook/iWork.qlgenerator": "iWork previews",
    "System/Library/CoreServices/BluetoothUIService.app": "Bluetooth pictures",
    "System/Library/GeoServicesData": "maps",
    "System/Library/Automator": "Automator",
    "System/Library/OnBoardingBundles": "welcome screens",
    "System/Library/ProductDocuments": "manuals",
    "System/Library/Messages": "Messages",
    "System/Library/Audio/Tunings": "other Macs' speakers",
    "System/Library/Filesystems/acfs.fs": "Xsan",
    "System/Library/Frameworks/Ruby.framework": "Ruby",
    "usr/standalone": "other Macs' firmware",
    "usr/share/firmware": "other Macs' firmware",
    "usr/share/tokenizer": "AI text",
    "usr/share/morphun": "Siri grammar",
    "usr/share/vim": "vim help",
    "usr/share/man": "manual pages",
    "usr/share/doc": "manuals",
    "usr/share/cups": "printing",
    "usr/libexec/postfix": "mail server",
    "usr/libexec/AssetCache": "download cache server",
}
DATA = {
    "Library/Application Support/Apple/Photos": "photo print products",
    "Library/WebServer/share": "web server manual",
    "Library/Documentation/License.lpdf": "manuals",
    "Library/Application Support/Apple/Grapher": "Grapher examples",
    "Library/Application Support/iLifeMediaBrowser": "media browser",
}
MODELS = re.compile(
    r"\.(mlmodelc|mlmodel|mlpackage|lm|espresso|mlmodelc\.bundle)(/|$)|\.espresso\.|\.(weights|weights_nonane|hwx|nlembedding|mov|m4v|mp4|exr|usdz|reality)$|/weights?\.bin$|/(regressiontree_landmark|rtree_landmark_tracking)\.dat$"
)
METAL = re.compile(r"/(default-binaryarchive|mxi-binaryarchive|mlx|VSTPrecompiledPipelines|mxi_archive)\.metallib$")
HEAVY = re.compile(
    r"^System/Library/(Private)?Frameworks/(MediaAnalysis|VisualLookUp|EmbeddingCore|CVNLP|CoreSceneUnderstanding|TextToSpeech\w*|VisionCore|Vision|CoreHandwriting|TextRecognition|VoiceServices|AvatarKitContent|CoreUSDEdit|VideoProcessing|Slideshows|Siri\w*|AppleDepth|TuriCore|ANSTKit|HeadphoneSettingsUI|FRC|GeoKit|ImagePlayground\w*|DialogEngine|VisualIntelligence\w*|Altruistic\w*|PhotoPrintProduct|AppleCVA|CorePhotogrammetry|SpeakerRecognition|SensitiveContentAnalysisML|GenerativeAssistant\w*|GameStoreKit|IntelligencePlatformCore|IntelligenceFlow\w*|DocumentUnderstanding|MCCKit\w*|CreateML\w*|SoundAnalysis|MusicUnderstanding|HomeAutomationInternal|CoreBluetoothUI|WebContentRestrictions|SetupAssistantSupportUI|ScreenTime\w*|PHASE)\.framework/"
)
KEEP = re.compile(
    r"(Info\.plist|version\.plist|CodeResources|\.strings|\.loctable|\.stringsdict|\.nib|\.metallib|/MacOS/[^/]+)$"
)


def under(p, t):
    return p == t or p.startswith(t + "/")


def drop(vol, p, size):
    w = rule(vol, p, size)
    return None if w and SKIP and re.search(SKIP, w) else w


def rule(vol, p, size):
    if vol == "System":
        for t, why in TREES.items():
            if under(p, t):
                return why
        if re.match(r"System/Library/(Extensions|Cryptexes)/(AGX\w*|AppleAfterburner)\.(bundle|kext)/", p):
            return "other Macs' graphics"
        if (
            p.startswith("System/Library/Desktop Pictures/")
            and size > 100_000
            and "Golden Gate" not in p
            and "Solid Colors" not in p
        ):
            return "other wallpapers"
        if p.startswith("System/Library/Wallpapers/") and p.endswith(".mov"):
            return "moving wallpaper"
        m = re.match(r"System/Library/LinguisticData/RequiredAssets_([\w-]+)\.bundle/AssetData/", p)
        if m and m[1] != "en" and not m[1].startswith("en-"):
            return "other languages"
        if (
            re.match(r"System/Library/LinguisticData/(?!RequiredAssets_en)[^/]+/", p)
            and size > 300_000
            and "/en" not in p
        ):
            return "other languages"
        if p.startswith(("System/Library/PrivateFrameworks/", "System/Library/Frameworks/", "System/iOSSupport/")):
            if MODELS.search(p):
                return "AI models and videos"
            if METAL.search(p):
                return "ready-made GPU programs"
            if HEAVY.match(p) and size > 65536 and not KEEP.search(p):
                return "data of unused AI, speech and photo frameworks"
        if (
            p.startswith("System/iOSSupport/")
            and re.search(
                r"/(HomeUI|WeatherUI|HomeUICommon|JournalUI|ImagePlayground\w*|PassKitUI|Home)\.framework/", p
            )
            and size > 65536
            and not KEEP.search(p)
        ):
            return "data of unused iPad frameworks"
    if vol == "Data":
        for t, why in DATA.items():
            if under(p, t):
                return why
        if p.startswith("System/Library/AssetsV2/PreinstalledAssetsV2/") and re.search(
            r"MobileAsset_(VoiceTrigger\w*|ContextKit|GameController\w*|\w*Siri\w*|\w*Speech\w*|\w*TTS\w*|MacinTalk\w*|\w*Voice\w*)/",
            p,
        ):
            return "Siri and speech"
        if p.startswith("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/MobileDevices") and p.endswith(
            (".icns", ".png", ".heic")
        ):
            return "pictures of other devices"
    if vol == "Preboot" and re.match(r"Cryptexes/OS/System/Library/Extensions/AGX\w*\.bundle/", p):
        return "other Macs' graphics"


SKIP = os.environ.get("SKIP", "")  # for finding out which rule breaks something: reasons to leave out
if SKIP:
    for T in (TREES, DATA):
        for k in [k for k, w in T.items() if re.search(SKIP, w)]:
            del T[k]
