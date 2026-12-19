/**
 * @file        src/app/android/java/dev/rexglue/app/ReXActivity.java
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

package dev.rexglue.app;

import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;

import org.libsdl.app.SDLActivity;

/**
 * The activity of a ReXGlue app. SDL runs SDL_main of the first library in the list on its own
 * thread.
 *
 * The libraries come from the meta-data "dev.rexglue.libraries" of the activity, a comma separated
 * list of library names without the lib prefix and the .so suffix, and default to main and SDL3.
 * The library with SDL_main loads first, so the libraries it pulls in use its operator new and
 * delete, as they use those of an executable on other hosts.
 *
 * The arguments come from the string array extra "args" of the launch intent, as in
 * {@code adb shell am start -n <package>/dev.rexglue.app.ReXActivity --esa args a,b}.
 *
 * Before the libraries load, XDG_CONFIG_HOME and XDG_DATA_HOME are set to the external files
 * folder of the app and TMPDIR to its cache folder.
 */
public class ReXActivity extends SDLActivity {
  private static final String TAG = "ReXGlue";
  private static final String LIBRARIES_KEY = "dev.rexglue.libraries";
  private static final String ARGUMENTS_KEY = "args";

  private String[] arguments = new String[0];

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    final String[] extra = getIntent().getStringArrayExtra(ARGUMENTS_KEY);
    if (extra != null) {
      arguments = extra;
    }
    try {
      final File files = getExternalFilesDir(null);
      if (files != null) {
        Os.setenv("XDG_CONFIG_HOME", files.getAbsolutePath(), true);
        Os.setenv("XDG_DATA_HOME", files.getAbsolutePath(), true);
      }
      Os.setenv("TMPDIR", getCacheDir().getAbsolutePath(), true);
    } catch (ErrnoException e) {
      Log.e(TAG, "Setting the app folders failed: " + e.getMessage());
    }
    super.onCreate(savedInstanceState);
  }

  @Override
  protected String[] getLibraries() {
    try {
      final ActivityInfo info =
          getPackageManager().getActivityInfo(getComponentName(), PackageManager.GET_META_DATA);
      final String names = info.metaData != null ? info.metaData.getString(LIBRARIES_KEY) : null;
      if (names != null && !names.isEmpty()) {
        return names.split(",");
      }
    } catch (PackageManager.NameNotFoundException e) {
      Log.e(TAG, "The activity has no meta-data: " + e.getMessage());
    }
    return new String[] {"main", "SDL3"};
  }

  @Override
  protected String getMainSharedObject() {
    return getContext().getApplicationInfo().nativeLibraryDir + "/lib" + getLibraries()[0] + ".so";
  }

  @Override
  protected String[] getArguments() {
    return arguments;
  }
}
