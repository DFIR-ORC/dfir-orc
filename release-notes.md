
## [10.4.1] - 2026-12-10
### Added
- Upload: BITS: add attribute 'keep_former_jobs' for element '<upload>' to keep the jobs and stored credentials of former runs (off by default)
- ToolEmbed: warn about upload configurations worth a review: upload to a Windows share (NTLM exposure), 'user' or 'password' ignored with AWSv4
- Outline, Outcome: add 'commit', the commit DFIR-ORC was built from

### Changed
- Upload: safer defaults for incomplete configurations, reported by ToolEmbed
    - Windows share (FileCopy, BITS with a 'file://' server): without 'user' and 'password' the connection is anonymous; they must be given together
    - Windows share: authscheme="Kerberos" requires 'user' and 'password' and blocks NTLM on Windows 11 24H2 / Server 2025 and later
    - Windows share: a connection that already exists to the server ('net use') is used instead of failing the upload
    - REST with a 'user' or a 'password' requires an explicit 'authscheme'
    - BITS and FileCopy without 'authscheme' are Anonymous without credentials and Negotiate with them
    - BITS over HTTP(S) requires 'user' and 'password' unless anonymous
    - mode="async" runs synchronously where it cannot work: FileCopy, BITS to a Windows share without credentials
- Upload: BITS to a Windows share: a pending job resumes with the configured account after DFIR-ORC exits or the host reboots
    - The credential is kept in the Windows Credential Manager while a job needs it; when it cannot be stored the upload is a synchronous file copy
- Upload: BITS: a new run cancels the jobs left by former runs before uploading (see 'keep_former_jobs'), a failed job is no longer left in the queue
- Yara v4.6.0

### Fixed
- CSV: every table was written empty on Windows XP and Server 2003 since 10.3.0
- CSV: a file name holding invalid UTF-16 lost the surrounding rows, about 1700 in NTFSInfo for one name
- Shadow copies: 32-bit binaries read wrong data above 4 GiB in a snapshot
- NTFSInfo, GetThis: offline $MFT: missing attributes or skipped records after a file using an extension record
- NTFSInfo, FileInfo: a PE file over 256MB is no longer copied whole in memory; over 4GB its hashes were left empty
- GetSamples: the image path of a module or autostart entry located on a network path is no longer opened, which let any user make DFIR-ORC authenticate to a server of their choice
    - Such a sample is reported with the new 'Authenticode' value 'NotCheckedRemotePath'
- RegInfo, FastFind: a crafted hive could crash or hang the registry walk
- WolfLauncher: a command could be lost and reported failed (0xFFFFFFFF) when the previous one ended at once
- WolfLauncher: an '<archive>' physical memory criteria with '>=' or '>' was displayed with the other operator
- WolfLauncher: '/Computer' and 'DFIR-OrcComputer' names holding a path separator or '..' could place an archive outside the destination directory
- Upload: BITS over HTTP(S): with a port in 'server' an archive already on the server was sent again
- ToolEmbed: remove unwanted warning for the 'url' attribute of a '<file>' element
- PartitionTable: a GPT partition ended one sector early
- GetSectors: 'DumpName' did not name the file written; a volume was dumped to an alternate data stream
- GetThis: accept 'QualifierThenFrn' as sample name format, as documented
- FastFind: in the XML output 'record_in_use' was always empty
- FastFind: the file system table ignored '/Computer'
- FastFind: 'statistics.json' is written next to the first output, not to the current directory

This release also contains numerous robustness fixes in the NTFS, FAT, shadow copy, registry and PE parsers. While none of the fixed issues are known to be exploitable, some may have security relevance. See the commit history for details.
