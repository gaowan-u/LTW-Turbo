package ltw.turbo;

import android.os.Bundle;

import com.getcapacitor.BridgeActivity;

public class MainActivity extends BridgeActivity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        registerPlugin(AllFilesAccessPlugin.class);
        registerPlugin(NpuInfoPlugin.class);
        registerPlugin(BuildInfoPlugin.class);
        super.onCreate(savedInstanceState);
    }
}
