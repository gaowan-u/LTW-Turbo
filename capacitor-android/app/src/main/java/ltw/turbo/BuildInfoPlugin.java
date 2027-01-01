package ltw.turbo;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Build;

import com.getcapacitor.JSObject;
import com.getcapacitor.Plugin;
import com.getcapacitor.PluginCall;
import com.getcapacitor.PluginMethod;
import com.getcapacitor.annotation.CapacitorPlugin;

@CapacitorPlugin(name = "BuildInfo")
public class BuildInfoPlugin extends Plugin {

    @PluginMethod
    public void getInfo(PluginCall call) {
        JSObject ret = new JSObject();
        try {
            PackageManager pm = getContext().getPackageManager();
            PackageInfo pi = pm.getPackageInfo(getContext().getPackageName(), 0);
            ApplicationInfo ai = getContext().getApplicationInfo();
            ret.put("versionName", pi.versionName == null ? "" : pi.versionName);
            ret.put("versionCode", Build.VERSION.SDK_INT >= Build.VERSION_CODES.P
                    ? pi.getLongVersionCode() : (long) pi.versionCode);
            ret.put("buildType", BuildConfig.BUILD_TYPE);
            ret.put("debuggable", (ai.flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0);
            ret.put("commit", BuildConfig.BUILD_COMMIT);
            ret.put("buildTime", BuildConfig.BUILD_TIME);
            ret.put("ciRun", BuildConfig.CI_RUN);
        } catch (Throwable t) {
            call.reject(t.getMessage() == null ? "无法读取构建信息" : t.getMessage());
            return;
        }
        call.resolve(ret);
    }
}
