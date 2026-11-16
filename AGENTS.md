# Notes for agents

- **Language: English** for code, comments, log messages, documentation, commit messages and issues in
  this repo (overrides any other default).
- Commits: Conventional Commits, `type(scope): description`, at most 72 characters, lower case, no full
  stop; the body explains why. Do not rewrite published history.
- **Never transmit without the operator's go-ahead** (frequency and power), and only with the tuner on
  (`AC001;`). Keying logic is tested against the simulated radio in `c/test/` first.
- Deploy to the router by writing `mango-remote.new` and `mv` (the running binary cannot be overwritten).
- Credentials never go into the repo; on the router they live in `/etc/mango-remote/credentials` (600).
