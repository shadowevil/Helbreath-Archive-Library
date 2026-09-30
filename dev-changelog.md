## Debug hba.lib hashes at Release speed

### Native

**Changed**
- Debug `hba.lib` builds `src/hash.cpp` (xxHash) optimized: MaxSpeed, AnySuitable inlining, intrinsics, BasicRuntimeChecks Default, SupportJustMyCode false, `/Zi`, still `/MDd` (the zstd Debug pattern), set per file in `projects/hba/hba.vcxproj`. Debug xxHash goes from about 1.9 to about 15 GB/s (measured, micro-benchmark), and Debug `hbacli verify` from 625 to 474 ms on tiles.hba and 221 to 186 ms on general.hba (measured, median of 9); Release is unchanged (425 -> 420, 168 -> 166 ms). The content hash check is unchanged and still enforced in Debug. No public API or format change (HBA-0029, requested by Helbreath as HB-0216).

Summary: Debug builds of the library no longer pay unoptimized hashing for the per-entry content check added in HBA-0009. (2026-09-30)
