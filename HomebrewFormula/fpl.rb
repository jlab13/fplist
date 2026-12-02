# The Homebrew formula of fpl (macOS), from the release tarball of GitHub. The repository is its
# tap (Homebrew finds formulae in HomebrewFormula/):
#
#   brew tap jlab13/fplist https://github.com/jlab13/fplist
#   brew install jlab13/fplist/fpl            (--HEAD: master)
#
# Homebrew 7 trusts a formula of a third-party tap that brew install names in full by itself.
#
# notcurses, cJSON and gettext are formulae of homebrew/core, curl and expat those of macOS;
# MAVLink (generated headers, no formula) is a resource here.
# tools/pkg/homebrew/build.sh builds it from the working tree instead, in a local tap (the url
# and sha256 point to a tarball of the working tree there).
# v0.1.0 does not build on macOS yet, so its sha256 is a placeholder: on the first release with
# macOS support set the url to its tag and the sha256 to `curl -sL <url> | shasum -a 256` (the
# tag pushed). Until then `brew install --HEAD` builds master.
class Fpl < Formula
  desc "Terminal editor of ArduPilot and PX4 parameters over MAVLink"
  homepage "https://github.com/jlab13/fplist"
  url "https://github.com/jlab13/fplist/archive/refs/tags/v0.1.0.tar.gz"
  sha256 "0000000000000000000000000000000000000000000000000000000000000000"
  license "MIT"
  head "https://github.com/jlab13/fplist.git", branch: "master"

  depends_on "cmake" => :build
  depends_on "pkgconf" => :build
  depends_on "cjson"
  depends_on "gettext"
  depends_on "notcurses"

  uses_from_macos "curl"
  uses_from_macos "expat"

  # the revision CMakeLists.txt names (FPL_MAVLINK_REV)
  resource "mavlink" do
    url "https://github.com/mavlink/c_library_v2/archive/d2062a25f05fc85213830427058401b0ec345430.tar.gz"
    sha256 "270eb2f37bf08cdcc313f87b7d795c4bbc10b6d230828f73485edc6de54e7a9e"
  end

  def install
    resource("mavlink").stage buildpath/"mavlink"
    # FULLY_DISCONNECTED: nothing is downloaded during the build, a missing library stops it
    system "cmake", "-S", ".", "-B", "build",
           "-DFPL_SYSTEM_NOTCURSES=ON",
           "-DFPL_SYSTEM_CJSON=ON",
           "-DFETCHCONTENT_SOURCE_DIR_MAVLINK=#{buildpath}/mavlink",
           "-DFETCHCONTENT_FULLY_DISCONNECTED=ON",
           *std_cmake_args
    system "cmake", "--build", "build"
    system "cmake", "--install", "build"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/fpl --version")
    # the serial ports of IOKit: none on a build machine, but the enumeration has to work
    system bin/"fpl", "--list"
    # the bundled translations and the Ukrainian catalog are where the binary looks for them
    assert_path_exists share/"fpl/px4/parameters_uk_UA.mt.ts"
    assert_path_exists share/"locale/uk/LC_MESSAGES/fpl.mo"
  end
end
