## Wrong keys are caught up front, empty encrypted entries are authenticated, Hba.Core reads stay safe under concurrent unloads, and a header peek tells whether an archive is encrypted

**Fixed**
- Reading an entry while another thread unloads it no longer returns nothing; at worst the entry is decoded again.
- The C++ library no longer accepts any key for an empty encrypted entry; its tag is now checked like every other entry's.
- `list`, `tree`, `inspect`, `stats` and `verify` on an encrypted archive refuse a wrong key with `error: wrong key for <archive>` instead of showing the file tree and failing later; hbacli also refuses before extracting or saving.

**Added**
- Hba.Core can tell whether a file is an archive and whether it is encrypted without a key or a full open, and `hbacs peek` prints the same.
- Both libraries can check a key right after opening (`VerifyKey` / `verify_key`), so a program can ask for the key again instead of failing on the first entry it reads.

Summary: A wrong key is now reported as a wrong key straight away, empty encrypted entries can no longer pass with any key, and programs built on Hba.Core can read entries from several threads safely and can ask for a key before opening an encrypted archive. (2026-10-31)
