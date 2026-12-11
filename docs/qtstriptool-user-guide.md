# Qt StripTool user guide

Qt StripTool displays timestamped EPICS Channel Access values for as many as
ten process variables. The graph and controls windows share one configuration;
changes made in Controls immediately affect the graph and acquisition.

This guide describes Qt StripTool 1.1.0. The legacy StripTool executable remains
available for workflows that depend on one of the documented differences and
for site-specific rollback.

## Start the application

```text
qtstriptool [--help] [--version] [-history=seconds] [-sampleCount=count] [configuration.stp]
```

`--help` (or `-h`) prints the application options and exits; `--help-all`
also lists Qt's standard options. `--version` (or `-v`) prints the version and
exits.

Qt StripTool defaults to Qt's Fusion style for consistent, compact controls
across desktop environments. Qt also consumes its standard command-line
options; for example, `qtstriptool -style adwaita example.stp` selects an
installed native style instead. Pass at most one configuration file.
For example, `qtstriptool -history=3600 -sampleCount=7200 beam.stp` opens
with a one-hour view and archive backfill, retaining up to 7200 live samples
per curve. These options override loaded configuration settings. History must
be an integer from 1 to 2147483647 seconds; sample count must be from 1 to 65536.
Double dashes and separate values are also accepted, such as `--history 3600`.

For a bare relative configuration name, Qt StripTool checks the current
directory and then each directory in `STRIP_FILE_SEARCH_PATH`. Absolute paths
and paths containing a directory component are used directly. With no
configuration argument, or if the explicit file cannot be loaded, the
application loads `StripTool.stp` from the current directory if it exists (this
name is not searched along `STRIP_FILE_SEARCH_PATH`) and otherwise starts with
compiled defaults. A loaded `StripTool.stp` becomes the current configuration:
its curves connect at startup, the graph status bar shows `Loaded` and its
path, and **File > Save** writes back to that file without asking for a name.
Use **File > Save As** to save elsewhere. Each failure is reported
on standard error with the file and line, such as
`qtstriptool: /data/beam.stp:2: invalid value for Strip.Time.Timespan; trying StripTool.stp`.
The message ends with `; trying StripTool.stp` only when a different
`StripTool.stp` exists and will be read next; otherwise it ends with
`; using defaults`.

Useful environment variables are:

| Variable | Current Qt behavior |
|---|---|
| `EPICS_CA_ADDR_LIST`, `EPICS_CA_AUTO_ADDR_LIST` and other EPICS CA variables | Used by EPICS Channel Access |
| `STRIP_FILE_SEARCH_PATH` | Path-list used to find a bare startup `.stp` name |
| `STRIP_HELP_PATH` | Local file or URL opened by **Help > Online Manual** instead of the documentation website |
| `QTSTRIPTOOL_ARCHIVER_URL` | Overrides the EPICS Archiver Appliance retrieval root or `data/getData.json` endpoint |
| `QT_QPA_PLATFORM`, `QT_STYLE_OVERRIDE` and standard Qt variables | Interpreted by Qt |
| `QTSTRIPTOOL_TEST_EXIT_AFTER_MS` | Test and automation hook, not for operator use: a positive integer makes the application quit that many milliseconds after startup, without a message; leave it unset |

Legacy X resource and printer environment variables are not consumed; see the
known differences in the compatibility guide.

## Configure curves

The Controls window opens at startup when no configuration file is given on
the command line, even if `StripTool.stp` was loaded from the current
directory, and is always available through **Window > Show Controls**. Its
**File > Dismiss** hides Controls while the graph window is open, including
when it is minimized. After **Dismiss Graph**, Controls is the only remaining window and cannot be
dismissed: **File > Dismiss** asks whether to exit, and **No** keeps Controls
open. **Window > Show Graph** in Controls shows the graph window again and
brings it to the front.

1. Enter a PV in the **PV** field and select **Connect**, or enter a name in an
   unused curve row. A PV name is limited to 63 bytes (a non-ASCII character
   takes more than one byte) and cannot contain whitespace or control
   characters. **Connect** warns about an invalid name and leaves it in the
   **PV** field for correction. **Modify** warns and leaves the curve unchanged.
2. Set Plot, Linear or Log 10 scale, precision, minimum, maximum, and color.
3. Select **Modify**, or press Return in that row's Name, Minimum, or Maximum
   field, to apply row edits. Changing the PV name clears metadata discovered
   from the previous PV and keeps settings you entered or loaded from a file.
   On an active curve, the Plot box and scale selector apply immediately.
   Hidden curves keep acquiring data. Log 10 requires positive manual limits.
   **Remove** frees the row and stops its acquisition.
4. Use the Timing tab to set history length, bounded sample count, the local
   `CPU_Usage` sampling interval, and the independent display-refresh interval.
5. Use Appearance for the graph title, graph colors, grid density, colored Y
   axes, and line width.

You can also hold the middle mouse button on a PV in an executing MEDM or
QtEDM display, drag it to the Controls or Plot window, and release. Dropping
on either screen fills unused curve slots, connects the PVs, and starts
plotting immediately. A display object with multiple PVs adds each distinct
name. Dropping an existing curve makes it plotted without adding a duplicate.
Drops onto curve editors add PVs rather than replacing the editor's text.
If the entire drop cannot fit in the ten slots, it is rejected and the status
bar shows the curve limit; remove a curve and try again.

QtEDM uses normal Qt text drag and drop. Its middle-button handling must
start an external Qt drag when leaving the display window; older QtEDM builds
require holding Ctrl while dragging. Rebuild and restart QtEDM to use the
modifier-free gesture. Legacy MEDM drops require the Linux
X11 backend and a build with libxcb development files available. In a Wayland
session, launch qtstriptool with `QT_QPA_PLATFORM=xcb` to receive MEDM drops
through XWayland. The runtime does not require Motif.

Y-axis scaling is graph-wide. **Auto Scale** is on by default and fits every
plotted curve to its visible data, including curves added while that mode is
active. Zooming or panning the value axis turns it off, starting from the
fitted range; select **Auto Scale** again to resume fitting. Unchecking
**Auto Scale** or choosing **Reset View** returns every curve to the Minimum
and Maximum shown in Controls; curves added afterward also use their
configured or provider-supplied limits.

`CPU_Usage` is a local pseudo-curve and does not open a Channel Access
subscription. To plot it, enter `CPU_Usage` (exact and case-sensitive) as a
curve name. It shows qtstriptool's own process CPU time, summed over all of
its threads, as a percentage of one CPU core, averaged over each `CPU_Usage`
sampling interval and capped at 100%. It does not show overall workstation
load. Channel Access curves record monitor updates as they arrive,
using workstation delivery time together with the IOC value and alarm
metadata; the sampling interval does not resample them. This common clock
keeps curves aligned when IOC clocks differ. Traces use step lines on both
linear and logarithmic axes. For logarithmic curves, choose positive limits; non-positive
samples create a gap and cannot be plotted on a base-10 scale.

## Work with the graph

The View menu can pause time scrolling, enable or disable auto-scroll, pan in time or
value, zoom either axis, toggle auto-scale (on by default), reset both axes,
clear data, and force a replot. Moving the pointer over the plot updates the
location readout.
Each X-axis tick has two labels: an offset relative to the right edge above,
and local clock time below. The rightmost relative label is always 0; earlier
ticks are negative. With auto-scroll, the right edge tracks the latest time.
With auto-scroll off, it is the end of the fixed visible range.
Offsets use seconds below a minute, minutes below an hour, hours below a day,
and days for longer windows. Hour-scale clock labels omit seconds, and
day-scale labels also show the month and day. Y-axis ticks use four significant
digits, adding more only to distinguish ticks in narrow ranges. Text margins
and legend rows adapt to the desktop font. The legend always shows each
curve's latest value and plotted limits in full; that column widens as needed
but does not shrink while the curve is unchanged, so the plot does not shift
as values update. Long PV names, units, and comments may be elided; hover over
the legend entry to see its full contents.
The toolbar uses arrows for panning, X+/X− for time zoom, and Y+/Y− for value
zoom. Right click a toolbar Pan or Zoom button for a smaller step, as in the
legacy graph. Vertical zoom uses logarithmic units for Log 10 curves.
Enabling auto-scroll preserves the visible duration and moves the right edge
to now. Toolbar time zoom remains in auto-scroll and keeps the right edge fixed;
mouse-wheel zoom keeps the pointer timestamp fixed and disables auto-scroll.
Resuming after Pause also preserves the duration. Reset View restores the
configured History length. Time zoom and pan steps that would move either edge
of the view more than about 146 years before or after 1970 are ignored.
The legend beside the plot shows each visible curve's name and latest value.
The latest value is rounded to six significant digits, as in the legacy legend;
a curve Precision above 6 keeps more digits, up to 15.
Click a legend entry to read that curve's value at the pointer location.

Drag the empty plot with the left button to pan. Left click an annotation box
to select it; hold the middle button on the box to move it. Right click the
graph for Show Controls, Auto Scroll, annotation, print, snapshot, export,
Dismiss Graph, and Exit commands.
**Annotate Here** creates a note at the clicked time and value. Double click
an annotation to edit its text, or double click empty plot space to add one.
Delete or Backspace removes the selected annotation. Annotations are runtime
graph state and are not saved in `.stp` files.

**View > Historical Range** retrieves the selected range from the EPICS
Archiver Appliance and joins returned samples with live data. The From time
must be earlier than the To time; otherwise an **Invalid Range** warning
appears, nothing is requested, and pending history requests continue. The From
and To fields accept times from 1970-01-01 to 2100-01-01 UTC. The
default retrieval root is `http://asddtn03.aps4.anl.gov:17668/retrieval`. Set
`QTSTRIPTOOL_ARCHIVER_URL` to another retrieval root, or directly to its
`data/getData.json` endpoint, before starting qtstriptool to override it.
HTTP redirects must keep the same scheme, host, and port. Set the override
to the final endpoint when a service redirects elsewhere.
Requests use automatic `lastSample` reduction to keep long ranges responsive:
the Archiver keeps the last sample in each bin, and the bin is sized from the
requested span so that each PV returns at most about 10,000 points, never less
than one second. Retrieval is asynchronous and implemented directly with Qt
Network; no Python runtime or external conversion command is required.
Archived scalar numeric values retain their archive timestamps, status, and
severity. `CPU_Usage` is a local live-only channel and is not sent to the
Archiver.

Archive responses are limited to 8 MiB and 100,000 data entries each. Up to ten
requests share a 32 MiB response-buffer budget, including responses waiting for
the background parser. A request exceeding a limit fails through the usual
history error handling; choose a smaller historical range to retry.

Each curve retains at most 65,536 archived samples or 2 MiB of raw archive
samples, whichever is smaller. Further history is reduced across the loaded
time span, preserving extrema and connection gaps within the point budget.
An **Archive history reduced** notice in the status bar appears when this
per-curve limit reduces a curve's archived samples; it does not report the
Archiver's `lastSample` bins. **View > Clear Data** cancels pending archive
requests, discards every curve's live and archived samples, and returns the
time axis to the History length with
auto-scroll on; archived history that was already retrieved is not requested
again automatically, so use **View > Historical Range** to reload it. Clearing
data or removing a curve releases its sample storage and clears that curve's
reduction notice. These archive limits
are separate from live samples.

Channel Access values are held as step lines until another monitor update or an
actual disconnect/error is received. A quiet PV may be marked **Stale** in the
Controls window, but silence alone does not end its plotted line because CA
monitors are not required to repeat unchanged values. An **Error** status from a
failed read, such as revoked read access, returns to **Live** when monitor
updates resume; a later disconnect still ends the plotted line with a gap.

Once a curve receives more live updates than its sample count, the oldest live
samples are discarded. Archived data is then held only until the first
discarded sample, and the graph leaves a gap from there to the oldest live
sample still retained rather than extending the last archived value across it.
That span is not requested from the Archiver automatically; use
**View > Historical Range** to retrieve it. The live buffer keeps discarding
its oldest samples after such a retrieval, and discarded samples newer than the
retrieved range are not marked with a gap again, so the last retrieved archived
value can again be held across them until you repeat the Historical Range
request for that span.

CA updates use a bounded GUI inbox. If incoming updates outrun processing, the
graph records a gap and the status bar reports lost observations; delivery then
continues from the latest channel state. Updates within the budget retain their
order. The CPU sample interval does not throttle CA monitor delivery.

When a Channel Access PV is added, qtstriptool also attempts a background
Archiver request for the configured History length (five minutes by default).
Set it in the Timing tab, a configuration file, or with `-history` at launch.
If the Archiver is unavailable
or has no usable data, this automatic backfill fails silently and live plotting
continues normally. Errors from an explicitly selected **Historical Range** are
still reported.

Zooming out or panning to a time before the retrieved history extends it
automatically. About half a second after the view settles, qtstriptool requests
only the newly exposed span for each archived curve and joins it to the data
already plotted. If you select a historical range that ends before the live
history begins, qtstriptool tracks that selection separately. Extending the
selection retrieves the newly visible data on either side, leaving the gap
to the live window alone. These requests are also silent. A span that failed is not
requested automatically again, even after the PV reconnects, until the curve is
removed and added again or the configuration is reloaded with **File > Open**
or **Open Recent**; changing a curve's PV name requests history for the new PV
instead. To retry sooner, use **View > Historical Range**.

Each automatic request uses the `lastSample` bin size for the span it covers
when it is sent. A History length above 10,000 seconds (about 2.8 hours), or a
zoom-out or pan that exposes more than 10,000 seconds at once, therefore
retrieves bins longer than one second. Zooming in later does not request that
history again at a finer interval, so a close-up or export of it shows at most
one sample per bin and can miss short spikes. To refine the current view, choose
**View > Historical Range** and select **OK**: the dialog starts with the
visible range, which is retrieved at the bin size for its own span (one second
for any range up to 10,000 seconds) and joined with the data already plotted.
Selecting **OK** also moves the graph to that range and turns auto-scroll off;
choose **View > Auto Scroll** to follow live data again.

## Open, save, export, and print

Configuration and data-export files support non-ASCII file and folder names.

- **File > Open**, **Save**, and **Save As** read and write Motif-readable
  `StripConfig 1.2` files. Open Recent is stored with Qt application settings.
  An Open error names the file and, for a malformed file, the failing line.
  Input is limited to 4 MiB, 64 KiB per line, and 10,000 lines. Save checks the
  same limits and leaves an existing file intact if the output would exceed one.
- **Restore Defaults** in Controls replaces the current model with compiled
  defaults.
- **Export Text** and **Export CSV** write samples in the visible time range.
  Qt uses one row per curve sample; legacy StripTool's dump files use one row
  per timestamp with separate curve columns. Timestamps are UTC in ISO 8601
  form with milliseconds, such as `2026-10-16T14:05:09.250Z`. Live Channel
  Access samples carry the workstation time at which each update was
  received, not the IOC timestamp; archived samples keep their archive
  timestamps. A row with value `nan` and severity 3 (INVALID) marks a gap
  from a disconnect, CA error, or lost updates. For a curve with archived
  history, such a row also marks the first live sample discarded from the
  buffer, where the graph's gap before the oldest retained live sample begins.
  A genuine NaN reading carries its own alarm severity. Earlier builds omitted
  gap rows, so downstream parsers should treat them as missing data rather
  than readings. CSV curve names beginning with a spreadsheet formula prefix
  receive a leading tab inside the quoted field. Consumers that require the
  original PV name should remove that tab after parsing the CSV.
- **Export SDDS** appears in the File menu and the plot's right-click menu when
  SDDS support was found at build time. It writes
  one binary SDDS page for the visible time range, with a double-precision
  `Time` column in Unix epoch seconds and one double-precision column per
  configured PV, in curve-slot order. PV columns carry their units and comments.
  Rows use the sorted union of sample timestamps, including fractional seconds;
  missing samples and disconnect gaps are NaN, without interpolation. For
  repeated timestamps within a curve, the last supplied sample wins. Configured
  curves are included even when their plot toggle is off. An empty range writes
  a valid zero-row page. The name `Time` is reserved, and invalid SDDS column
  names or duplicate PV names cause an export error. Use text or CSV when alarm
  status and severity are needed. SDDS output is uncompressed binary regardless
  of the chosen filename suffix. A failed export preserves an existing file.
- **Save Snapshot** writes the graph as PNG or JPEG according to the chosen
  filename/filter. If the filename has no extension, the selected format's
  `.png` or `.jpg` extension is added automatically.
- **Print** and **Print Preview** render the graph through Qt PrintSupport.
  Available printers and PDF support come from the platform's Qt print backend.

Saving always writes the complete supported model. Legacy partial group
load/save selection is not present.

## Get help

The graph and Controls windows have the same **Help** menu:

| Command | What it does |
|---|---|
| **Help Topics** (F1) | Opens this guide in a Help window. It works offline. From Controls, it opens at *Configure curves*. |
| **Keyboard Shortcuts** | Opens the keyboard and mouse reference in the Help window. |
| **Online Manual** | Opens the documentation website in your browser, or the file or URL in `STRIP_HELP_PATH` when that is set. |
| **About Qt StripTool** | Shows the version, credits, and Qt and EPICS versions. **Open help** there opens this guide. |

The Help window stays open while you work. Choosing Help again from the same
window (graph or Controls) brings that window's Help forward; the graph and
Controls each keep their own Help window, so both can be open at once. Pick a
topic in the sidebar or just scroll; the sidebar follows along. The
**Online manual** button opens the same place as **Help > Online Manual**.

To search the guide, press Ctrl+F (Command+F on macOS) and type. Search
ignores case, highlights every match, and wraps around at either end. Press
Enter or F3 for the next match, Shift+Enter or Shift+F3 for the previous one,
and Escape to close Help.

A few other keys save trips to the mouse:

- In Controls, Return in the PV field connects the PV, and Return in a
  curve's Name, Minimum, or Maximum field applies **Modify**.
- In the graph, Delete or Backspace removes the selected annotation.

## Launch-script and desktop migration

Migrate one launcher at a time and preserve an explicit rollback command:

```sh
# old
exec /opt/epics/extensions/bin/$EPICS_HOST_ARCH/StripTool "$config"

# Qt StripTool
exec /opt/epics/extensions/bin/$EPICS_HOST_ARCH/qtstriptool "$config"
```

Keep the `.stp` argument and relevant CA/search-path environment unchanged.
Keep the legacy binary under its own name during a site rollout; an alias is not installed by this release.
For a fast rollback, retain the old launcher or add a site-owned selector that
names both executables explicitly.

`make install-qt-package` installs
`org.epics.qtstriptool.desktop` on Unix-like systems. Desktop databases may
need their normal administrator refresh after package installation. The
project does not register a system-wide `.stp` MIME type; sites that want file
association should define and review one in their native package rather than
changing the executable name.

## Troubleshooting

- **Build says EPICS Base is missing:** set `EPICS_BASE` to a built Base tree
  containing `include/cadef.h` and host libraries.
- **Build says Qt is missing:** install Qt 5.15 or Qt 6 development files for
  Core, Gui, Widgets, Network, and PrintSupport, plus the matching `moc` and
  `rcc` tools, or select an installed major with `QT_VERSION=5|6`. Qt Test is
  also required to run the tests, and the Windows build requires it to build
  at all.
- **PV remains disconnected:** verify the PV with site CA tools and check the
  EPICS CA address-list environment and network path.
- **Startup file is not found:** use an absolute path or inspect
  `STRIP_FILE_SEARCH_PATH`; directory-containing paths are not searched.
- **Historical Range fails:** check the configured Archiver Appliance endpoint and network access; local CPU_Usage has no archive data.
- **Help should open site documentation:** set `STRIP_HELP_PATH` to a
  reachable URL or an existing local file; **Help > Online Manual** then opens
  it. **Help Topics** always shows the guide built into the application.
- **Visual or printer output differs from Motif:** Qt uses the active platform
  style, fonts, DPI, and print backend. Review the appearance guide before
  treating pixel differences as defects.
