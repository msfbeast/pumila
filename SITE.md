# Pumila website

Open [site/index.html](site/index.html) directly in a browser from a local checkout.
The illustration and 45-second captioned video are local. No package manager or analytics are required.
The source and documentation links open files in the checkout. The Pages build uses the workflow repository,
commit and configured site URL to generate permanent document links and a social preview without JavaScript.
The local source link opens the README. The published link opens the GitHub repository.

For a future public release, select GitHub Actions as the Pages source in the fork, then manually run
**Pumila project website** on the default branch. Only the generated HTML and six public assets go into `build/pages/`. The workflow has no push trigger.
See [GitHub’s Pages workflow guide](https://docs.github.com/en/pages/getting-started-with-github-pages/using-custom-workflows-with-github-pages).
Review the source, video and deployment environment before publishing.

The demo is a silent 1080 × 810 H.264 encode of the 45-second launch edit by Sajid Khan. The poster comes
from the same footage. The hardware reveal is continuous. The subsequent edited clips include a sped-up boot.
The vector illustration is schematic and should not be used as a wiring diagram.

## Updating the timeline

The [development timeline](site/index.html#timeline) is a dated editorial snapshot. Keep milestones
in chronological order and label observations as physical, QEMU or host tests. The [test record](malum-xlate/pi3/desktop_image/RESULTS.md)
covers the original filmed boot. Later profiling, storage, CPU and VideoCore experiments are separate
from that baseline. Dates indicate evidence or review dates, not promised delivery dates.

The CPU comparison uses one instrumented boot per configuration. Values are rounded to the nearest second
and ordered by original, kernel, library and combined builds. Keep the initial four-core HTML chart and the
interactive data in sync. Do not compare these wall-clock times to the physical footage. For local HTTP
previews use a server with byte-range support, so clicking a video chapter can seek immediately.
