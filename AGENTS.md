# MyAmp project instructions

- Keep MyAmp as small and light as practical for the features it needs. Preserve the single portable Windows executable. Prefer native Windows APIs and the audio library already in the project. Add dependencies only when the feature requires them.
- Before fixing a bug, trace the cause through the existing code. Change the logic that causes the problem and remove any workarounds that the fix makes obsolete. Keep one clear path for each behavior.
- Review each change for avoidable memory use, work while idle or playing, extra threads, polling, and executable size. Reuse existing logic when it fits. Prefer simple code and clear behavior over small savings that make the app harder to maintain.
- After changes to the app or build, compile the portable executable and compare its size with the previous version. When a change could affect memory or CPU use, compare the same workload if possible. Report what was measured and any checks that could not be completed.
