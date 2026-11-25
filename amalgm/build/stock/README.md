# The Git each system already has

Setup puts our Git first on the PATH, in place of the Git the person had.
These files make ours answer as that Git did, with nothing written per
machine: each is copied unchanged into the install as `etc/gitconfig`, the
system configuration the runtime later adds its endpoint to.

- `[include] path` names the system configuration of each stock Git at its
  default place. Git passes over an include whose file is not there, so one
  list serves every machine, and an installed stock Git's settings (its
  password helper, line endings, symlinks, long paths, file cache, TLS
  backend) apply to ours as they apply to it.
- `amalgm.path` names the folders where each stock Git keeps the programs
  its settings name (a password helper, git-lfs, sh). Ours searches them
  after its own folders and before the PATH it was given, as that Git's own
  wrapper would, so `credential.helper=osxkeychain` or `manager` runs that
  Git's own helper, the one the keychain already trusts. A folder that is
  not there is passed over. Ours reads `amalgm.path` from this file only.

The attributes file of the stock Git (`ETC_GITATTRIBUTES`) is fixed at build
time by each system's build script. A stock Git kept anywhere else needs one
more `[include] path` line and one more `amalgm.path` line in this file.
