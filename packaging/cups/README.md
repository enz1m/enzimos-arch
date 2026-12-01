# CUPS pause after the current job

The Arch 2:2.4.20-2 build can immediately pause a printer or hold newly created
jobs. The immediate pause interrupts the active backend, so resuming can replay
an already delivered job that CUPS has yet to acknowledge. Holding new jobs
also allows already pending jobs to start and does not reliably block the
two-request Create-Job and Send-Document submission path on this version.

The patch enables the standard IPP Pause-Printer-After-Current-Job operation
using the existing printer operator policy. The scheduler keeps the assigned
job running and stops the queue before dispatching more jobs. A resume during
that interval clears the scheduled pause. The command-line entry point is
`cupsdisable --after-current QUEUE`. Existing immediate stop and hold controls
retain their behavior.

Run `tools/build-cups-pause /build/NEW_OUTPUT_DIRECTORY` with the Arch recipe's
build dependencies and Git available. The tool builds the pinned commit of
upstream's 2.4.x branch, which carries security fixes released after v2.4.20.
It uses the pinned Arch 2:2.4.20-2 recipe without Arch's Issue 1751 patch,
which the branch already contains, adds the scheduler patch and builds cups
and libcups 2:2.4.20.r93.g17f067f1-1.
Pass the generated `build.json` to `tools/build-os-repo --reports` alongside
the desktop runtime that includes the Settings PolicyKit helper. Repository
assembly requires matching cups and libcups releases when supplied. The desktop
packager adds the minimum CUPS release when it stages the queue helper. Keep the patch with later CUPS updates until the replacement
build supports the operation and passes the queue and acknowledgement checks.
