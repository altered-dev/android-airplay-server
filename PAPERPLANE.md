# Paperplane receiver sources

This branch contains the native receiver sources for [Paperplane](https://github.com/altered-dev/paperplane). Build the receiver shim with the [Paperplane native build script](https://github.com/altered-dev/paperplane/tree/main/feature/airplay#rebuild). The upstream Android app and its Gradle build remain available on the fork's default branch.

This branch starts at [`a46cca0`](https://github.com/jqssun/android-airplay-server/tree/a46cca0a6a1274e9e33c0e750f0f1c1eb1d881ea), the source revision of upstream release v0.0.36. The copy of UxPlay in `app/src/main/cpp/third_party/UxPlay` starts at [FDH2/UxPlay `df67c21`](https://github.com/FDH2/UxPlay/tree/df67c212a433cf6dda3676dd40c097900d24e645). Separate commits record that import and the changes used by Paperplane. UxPlay retains its own license and notices.
