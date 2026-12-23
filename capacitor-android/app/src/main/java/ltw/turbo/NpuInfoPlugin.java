package ltw.turbo;

import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.os.Build;

import com.getcapacitor.JSObject;
import com.getcapacitor.Plugin;
import com.getcapacitor.PluginCall;
import com.getcapacitor.PluginMethod;
import com.getcapacitor.annotation.CapacitorPlugin;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.Locale;

@CapacitorPlugin(name = "NpuInfo")
public class NpuInfoPlugin extends Plugin {

    @PluginMethod
    public void detect(PluginCall call) {
        JSObject ret = new JSObject();
        try {
            fillInfo(ret);
        } catch (Throwable t) {
            ret.put("hasNpu", false);
            ret.put("confidence", "unknown");
            ret.put("summary", "检测失败");
            ret.put("error", t.getMessage() == null ? t.getClass().getSimpleName() : t.getMessage());
        }
        call.resolve(ret);
    }

    private void fillInfo(JSObject ret) throws Exception {
        String socManufacturer;
        String socModel;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            socManufacturer = safe(Build.SOC_MANUFACTURER);
            socModel = safe(Build.SOC_MODEL);
        } else {
            socManufacturer = safe(Build.MANUFACTURER);
            socModel = safe(Build.HARDWARE);
        }

        ret.put("socManufacturer", socManufacturer);
        ret.put("socModel", socModel);
        ret.put("hardware", safe(Build.HARDWARE));
        ret.put("board", safe(Build.BOARD));
        ret.put("device", safe(Build.MODEL));
        ret.put("sdkInt", Build.VERSION.SDK_INT);

        PackageManager pm = getContext().getPackageManager();
        ret.put("featureNpu", pm.hasSystemFeature("android.hardware.npu"));
        ret.put("featureNeuralNetworks", pm.hasSystemFeature("android.hardware.neuralnetworks"));

        JSONArray matchedFeatures = new JSONArray();
        try {
            FeatureInfo[] features = pm.getSystemAvailableFeatures();
            if (features != null) {
                for (FeatureInfo feature : features) {
                    if (feature == null || feature.name == null) continue;
                    String lower = feature.name.toLowerCase(Locale.ROOT);
                    if (lower.contains("npu") || lower.contains("neural") || lower.contains("neuro")
                            || lower.contains("apu") || lower.contains("hexagon") || lower.contains("qnn")
                            || lower.contains("davinci") || lower.contains("da_vinci")) {
                        matchedFeatures.put(feature.name);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        ret.put("matchedFeatures", matchedFeatures);

        JSONArray devices = new JSONArray();
        int acceleratorCount = 0;
        boolean nnapiAvailable = false;
        long runtimeLevel = -1;
        String nnapiError = null;

        if (Build.VERSION.SDK_INT >= 29 && NpuNative.isAvailable()) {
            String raw = NpuNative.queryNnapi();
            if (raw != null) {
                nnapiAvailable = true;
                String[] lines = raw.split("\n");
                for (String line : lines) {
                    if (line.isEmpty()) continue;
                    String[] p = line.split("\t", -1);
                    if (p.length < 2) continue;
                    if ("RUNTIME".equals(p[0])) {
                        runtimeLevel = parseLong(p[1], -1);
                    } else if ("ERROR".equals(p[0])) {
                        nnapiError = p[1];
                    } else if ("DEV".equals(p[0]) && p.length >= 5) {
                        JSONObject dev = new JSONObject();
                        dev.put("name", p[1]);
                        dev.put("type", p[2]);
                        dev.put("version", p[3]);
                        dev.put("featureLevel", parseLong(p[4], -1));
                        if (p.length >= 6) {
                            int extensions = parseInt(p[5], -1);
                            if (extensions >= 0) dev.put("extensions", extensions);
                        }
                        devices.put(dev);
                        if ("ACCELERATOR".equals(p[2])) acceleratorCount++;
                    }
                }
            } else {
                nnapiError = "native probe returned null";
            }
        } else if (Build.VERSION.SDK_INT < 29) {
            nnapiError = "Android 10 以下不支持 NNAPI 设备枚举";
        } else {
            nnapiError = "NPU 检测库未加载";
        }

        ret.put("nnapiAvailable", nnapiAvailable);
        ret.put("nnapiAcceleratorCount", acceleratorCount);
        ret.put("nnapiDevices", devices);
        if (runtimeLevel >= 0) ret.put("nnapiRuntimeFeatureLevel", runtimeLevel);
        if (nnapiError != null) ret.put("nnapiError", nnapiError);

        String haystack = (socManufacturer + " " + socModel + " " + Build.HARDWARE + " "
                + Build.BOARD + " " + Build.MANUFACTURER).toLowerCase(Locale.ROOT);
        String modelUpper = socModel.toUpperCase(Locale.ROOT);
        String vendor = null;
        String name = null;

        if (haystack.contains("mediatek") || haystack.contains("mtk") || modelUpper.startsWith("MT")) {
            vendor = "MediaTek";
            name = "MediaTek APU（NeuroPilot）";
        } else if (haystack.contains("qualcomm") || haystack.contains("qcom")
                || modelUpper.startsWith("SM") || modelUpper.startsWith("SDM")
                || modelUpper.startsWith("MSM") || modelUpper.startsWith("APQ")
                || modelUpper.startsWith("QCS")) {
            vendor = "Qualcomm";
            name = "Qualcomm Hexagon NPU";
        } else if (haystack.contains("hisilicon") || haystack.contains("kirin")) {
            vendor = "HiSilicon";
            name = "HiSilicon Da Vinci NPU";
        } else if (haystack.contains("google") || haystack.contains("tensor")) {
            vendor = "Google";
            name = "Google Tensor NPU/TPU";
        } else if (haystack.contains("exynos") || modelUpper.startsWith("S5E")) {
            vendor = "Samsung";
            name = "Samsung Exynos NPU";
        } else if (haystack.contains("unisoc") || haystack.contains("spreadtrum")) {
            vendor = "Unisoc";
            name = "Unisoc NPU（视型号而定）";
        }

        boolean confirmed = acceleratorCount > 0;
        boolean inferred = name != null;
        boolean hasNpu = confirmed || inferred;
        String confidence = confirmed ? "confirmed" : (inferred ? "inferred" : "none");
        String summary;
        if (confirmed) {
            summary = name != null ? name + " · NNAPI 加速器" : "NPU · NNAPI 加速器";
        } else if (inferred) {
            summary = name + " · 按 SoC 推断";
        } else {
            summary = "未检测到";
        }

        ret.put("hasNpu", hasNpu);
        ret.put("confidence", confidence);
        ret.put("summary", summary);
        if (vendor != null) ret.put("npuVendor", vendor);
        if (name != null) ret.put("npuName", name);
    }

    private static String safe(String value) {
        return value == null ? "" : value.trim();
    }

    private static long parseLong(String value, long fallback) {
        try {
            return Long.parseLong(value);
        } catch (Exception e) {
            return fallback;
        }
    }

    private static int parseInt(String value, int fallback) {
        try {
            return Integer.parseInt(value);
        } catch (Exception e) {
            return fallback;
        }
    }
}
