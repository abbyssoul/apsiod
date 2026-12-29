# Contributing

Thank you so much for your interest in contributing!
This project is in active development and all contributions are welcomed.

There are multiple ways you can help. For example you can [Submit a patch](#submitting-patch) or you can [Contribute documentation](#submitting-docs). If you have encountered an issue while using apsiod please [Report errors or bugs](#reporting-bugs) to help us fix the issue. If you feel that apsiod is missing something feel free to [Request a feature/improvement](#requesting-feature) - it might be that other people can benefit from this feature.

## Submit a patch
If you want to fix an issue or add a feature - code contribution is the best way to do it. Easiest way to submit a patch is by raising a pull request (PR):

* Clone the project.
* Make any necessary changes to the source code. Please see [coding convention](docs/coding_convention.md) about code style.
* Include any [additional documentation](#contribute-documentation) the changes might be needed.
* When adding new feature it is essential to write tests that verify that your contribution works as expected.
* When fixing existing issues it is essential to update existing tests accordingly.
* All code changes are subject to automatic code quality checks run as part of CI. Code changes can not be accepted if they fail quality check so please make sure this checks pass by run `make codecheck` locally before submitting.
* Write clear, concise commit message(s) using [conventional-changelog format](https://github.com/conventional-changelog/conventional-changelog-angular/blob/master/convention.md).
* Go to https://github.com/abbyssoul/apsiod/pulls and open a new pull request with your changes.
* If your PR is connected to an open issue, add a line in your PR's description that says `Fixes: #123`, where `#123` is the number of the issue you're fixing.

### Testing
This project is committed to maintaining highest level of code quality. That is why any new feature submitted must be covered by expensive unit tests and pass code quality checks.
For fixes it is natural that existing test coverage was not sufficient to vet it. Thus it is expected that exising tests will be extended to cover issue being fixed when ever possible. This helps to avoid re-occurrence of the issue as code changes over time.

* `make test` runs the unit tests: the configuration file.
* `make test-integration` runs the daemon with clients over TLS and Unix sockets. Add tests of its behaviour to
  [test_apsiod.py](test/integration/test_apsiod.py). It needs Python 3.9 and the `openssl` command.
* `make test-client` runs `mount.9pfuse` with a daemon, see its [README](client/README.md). It needs `/dev/fuse`,
  `fusermount3` and `ss`, but not root.
* Real mounts need root. [9p-serial](https://github.com/abbyssoul/9p-serial) has a script that runs a command as root in
  a virtual machine, with `mount.9ps` installed:

  ```shell
  COMMAND="cd $PWD && APSIOD=build/Release/bin/apsiod python3 test/integration/test_apsiod.py -v" \
      ../9p-serial/tests/vm/run.sh
  ```
* The systemd units, with several users, are tested in the same machine:

  ```shell
  COMMAND="exec bash $PWD/test/vm/units.sh $PWD/build/Release" ../9p-serial/tests/vm/run.sh
  ```

## Speed

`test/speed/compare.sh` compares apsiod with the kernel's NFS server in the same virtual machine, on simulated networks.
A round takes up to 3 minutes. Give the medians of three, and nothing else to do for the computer meanwhile:

```shell
KERNEL=/path/to/vmlinuz TIMEOUT=600 \
  COMMAND="export NETWORKS=lan ROUNDS=3; exec bash $PWD/test/speed/compare.sh $PWD/build/Release/bin/apsiod" \
  ../9p-serial/tests/vm/run.sh | grep RESULT
```

To include the [client](client/README.md), add `FUSE9P=/path/to/mount.9pfuse` and, for example,
`SYSTEMS='nfs-mtls fuse fuse-sync 9p'` to the `export`. `compare.sh` has the list of systems.

The tests whose names begin with `again` repeat work after a pause of 35 seconds (`--pause`), which shows what a client
remembers. They only run if they are named: `OPTIONS='--only again_list,again_read,again_git,again_missing,again_make'`.

`test/speed/real.sh` does the same with two real computers. With `OTHER_APSIOD`, it measures a second version as well. Its start explains the commands and settings, and
[docs/real-machines.md](docs/real-machines.md) is the plan. `test/speed/table.py` shows the results. After changing it,
rehearse it, which takes a minute and a half:

```shell
KERNEL=/path/to/vmlinuz COMMAND="export FUSE9P=/path/to/mount.9pfuse; \
  exec bash $PWD/test/speed/rehearse.sh $PWD/build/Release/bin/apsiod" ../9p-serial/tests/vm/run.sh
```

[docs/nfs-comparison.md](docs/nfs-comparison.md) has the results and what they mean.

## Reporting errors or bugs
If you think you run into an error or bug with the project please let us know. It is possible that other users also might experience issues. To report an issues:
* Open an Issue at https://github.com/abbyssoul/apsiod/issues
* Include *reproduction steps* that someone else can follow to recreate the bug or error on their own.
* It helps if you can specify what expected behaviour/outcome was and what was the actual result.
* Provide project and platform versions (OS name, compiler version), depending on what seems relevant. If not, please be ready to provide that information if maintainers ask for it.


## Request a feature/improvement
If the project doesn't do something you need or want it to do you can create a feature request. It is possible that there are othere users who need the same functions. To request a feature:

* Open an Issue at https://github.com/abbyssoul/apsiod/issues
* Provide as much context as you can about what you're running into.
* Please try and be clear about why existing features and alternatives would not work for you.

## Contributing documentation
Documentation is essential part of any project. To contribute documentation:

* Clone the project.
* Edit or add any relevant documentation.
* Make sure your changes are formatted correctly and consistently with the rest of the documentation.
* Re-read what you wrote, and run a spell-checker on it to make sure you didn't miss anything.
* Write clear, concise commit message(s) using [conventional-changelog format](https://github.com/conventional-changelog/conventional-changelog-angular/blob/master/convention.md). Documentation commits should use `docs(<component>): <message>`.
* Go to https://github.com/abbyssoul/apsiod/pulls and open a new pull request with your changes.
* If your PR is connected to an open issue, add a line in your PR's description that says `Fixes: #123`, where `#123` is the number of the issue you're fixing.
