# DeniDesk custom sources: Windows verification

Run [51682430906](https://github.com/DeniSuba/Lumedesktop-RU/actions/runs/51682430906) compared the unchanged compatible preview `e3e2225db308587d0b763cb15bfd653c299509c9` (job 159760894284) with custom-source integration `1ac413e2f58768e32739d6a47980890d62ea2a2f` (job 159760894632) using Windows Server 2022 and the same full wallpaper-session CTest. Both jobs remain marked failed. Each of the 13 original failure reasons is identical; all 21 baseline passing session cases still pass, plus the new custom-source lifecycle. The new page protocol, catalogue/library and transport tests pass, including the actual loopback network to owning actor to verified local import and restart. These results establish no additional full-session regression in this run, not that the whole baseline is green.

Existing failing cases (not disabled or rewritten):
- balanced-confirmed-full-queue: full page queue permits confirmed no-op but still rejects a real policy change
- balanced-confirmed-restore: already confirmed policy must not expire behind slow restore I/O
- balanced-during-restore: mode cannot report success before the restore actor executes it
- balanced-playback-shutdown: shutdown interrupts a genuinely running MPV mode transaction
- balanced-playback-timeout: blocked startup mode request expires
- balanced-playback: initial restored settings reach MPV before playback
- balanced-preferences: read isolated import fixture
- balanced-request-order: confirmed value cannot bypass an earlier outstanding opposite request
- balanced-shutdown: shutdown promptly cancels unexecuted mode work even during restore
- balanced-timeout: queued mode expires without waiting indefinitely for restore I/O
- early-resume-playback: each independent early display return refreshes the child and retains manual pause
- failed-static-switch: rejected video switch publishes its original playback error
- foreground-app-pauses-video-in-place: balanced mode pauses video as soon as another application is foreground

The signed-original package has a separate focused source lifecycle CTest and the complete protocol/catalogue/transport tests in addition to the prior compatible-preview checks. The unmodified full session suite remains available and is still run by the integration workflow; its failures must be resolved separately before declaring all wallpaper sessions green. The preview is not a production or universal installer.
