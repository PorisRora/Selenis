// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import com.tyranor.runtime.selenis.GameInspection;
import java.nio.charset.StandardCharsets;

/** Offline launcher labels for the kernel's platform decision. */
public final class PlatformInspectionTest {
    private PlatformInspectionTest() {}

    private static GameInspection parse(String status, boolean ready) {
        String json = "{\"schema_version\":1,\"can_launch\":" + ready
                + ",\"status\":\"" + status + "\",\"pack_count\":2,\"script_os_mode\":\"dynamic\"}";
        return GameInspection.parseKernelJson(json.getBytes(StandardCharsets.UTF_8));
    }

    private static void check(String status, String feature) {
        GameInspection info = parse(status, true);
        assert info.canLaunch && info.isKernelVerified() && !info.hasUiWarning();
        assert GameInspectionDialog.concisePillLabel(info).equals("PC 界面兼容 · 2 卷");
        assert GameInspectionDialog.homePillLabel(info, false).equals("PC 界面兼容 · 2 卷");
        assert GameInspectionDialog.homePillLabel(info, true).equals("PC 界面兼容 · 2 卷 · E-mote");
        assert GameInspectionDialog.verdictHeadline(info).contains(feature);
        assert GameInspectionDialog.conciseStageSubtitle(info, false, false, false).contains(feature);
        GameInspection denied = parse(status, false);
        assert !GameInspectionDialog.concisePillLabel(denied).contains("PC 界面兼容");
        assert !GameInspectionDialog.homePillLabel(denied, true).contains("PC 界面兼容");
        assert !GameInspectionDialog.verdictHeadline(denied).startsWith("可启动");
    }

    public static void main(String[] args) {
        check("ready_pc_tables", "PC 配置表");
        check("ready_pc_ui", "PC 界面图片");
        assert GameInspectionDialog.concisePillLabel(parse("ready_android_tables", true))
                .equals("原生安卓 · 2 卷");
        assert GameInspectionDialog.concisePillLabel(parse("ready_script_windows", true))
                .equals("PC 表模式 · 2 卷");
        assert !GameInspectionDialog.verdictHeadline(parse("blocked_missing_android_tables", false))
                .startsWith("可启动");
        assert GameInspectionDialog.homePillLabel(parse("ready_android_tables", true), false)
                .equals("游戏信息 · 2 卷");
        assert GameInspectionDialog.homePillLabel(parse("ready_script_windows", true), true)
                .equals("游戏信息 · 2 卷 · E-mote");
        System.out.println("PlatformInspectionTest PASS");
    }
}
