/*
 * BackAccessibilityService.java -- T9-49: 系统级「返回」注入能力。
 *
 * 为什么要它：这台机器没有导航栏（AliSystemUI 只有一条 15px、不可聚焦的 BottomBar），
 * 前台 App 一旦把触摸自己吃掉（例：红果TV 播放页点/滑全无反应），用户就再也退不出来。
 * 我们没有 INJECT_EVENTS（signature 权限），所以在系统里注册一个无障碍服务，
 * 用 AccessibilityService.performGlobalAction(GLOBAL_ACTION_BACK / HOME) 发全局按键，
 * 这条路径不需要 root，也不需要平台签名。
 *
 * 服务本身不监听任何事件：只借它拿全局动作的能力，所以 eventTypes = 0，
 * 全部按运行时 AccessibilityServiceInfo 配置（工程没有 res/ 树，不能写 meta-data）。
 *
 * 开启方式（部署时由 root 侧一次性写入，见 deploy 脚本）：
 *   settings put secure enabled_accessibility_services \
 *       com.tgz02.voice/com.tgz02.voice.BackAccessibilityService
 *   settings put secure accessibility_enabled 1
 */
package com.tgz02.voice;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.content.Intent;
import android.util.Log;
import android.view.accessibility.AccessibilityEvent;

public class BackAccessibilityService extends AccessibilityService {

    static final String TAG = "T9BackA11y";

    private static volatile BackAccessibilityService sInstance;

    /** 服务是否已连上（没连上时调用方应回落到 root 兜底） */
    static boolean ready()
    {
        return sInstance != null;
    }

    @Override
    protected void onServiceConnected()
    {
        super.onServiceConnected();
        try {
            AccessibilityServiceInfo info = new AccessibilityServiceInfo();
            info.eventTypes = 0;                                    // 不订阅任何事件
            info.feedbackType = AccessibilityServiceInfo.FEEDBACK_GENERIC;
            info.flags = AccessibilityServiceInfo.FLAG_INCLUDE_NOT_IMPORTANT_VIEWS;
            info.notificationTimeout = 0;
            setServiceInfo(info);
        } catch (Throwable t) {
            Log.w(TAG, "setServiceInfo failed: " + t);
        }
        sInstance = this;
        Log.i(TAG, "connected");
        Tgz02App.appendDiag(this, "a11y=connected");
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event)
    {
        /* 不需要事件 */
    }

    @Override
    public void onInterrupt()
    {
        sInstance = null;
        Tgz02App.appendDiag(this, "a11y=interrupted");
    }

    @Override
    public boolean onUnbind(Intent intent)
    {
        sInstance = null;
        Tgz02App.appendDiag(this, "a11y=unbound");
        return super.onUnbind(intent);
    }

    /** 发一次全局返回；服务没连上返回 false */
    static boolean sendBack()
    {
        BackAccessibilityService s = sInstance;
        if (s == null) return false;
        try {
            return s.performGlobalAction(AccessibilityService.GLOBAL_ACTION_BACK);
        } catch (Throwable t) {
            Log.w(TAG, "back failed: " + t);
            return false;
        }
    }

    /** 发一次回桌面 */
    static boolean sendHome()
    {
        BackAccessibilityService s = sInstance;
        if (s == null) return false;
        try {
            return s.performGlobalAction(AccessibilityService.GLOBAL_ACTION_HOME);
        } catch (Throwable t) {
            Log.w(TAG, "home failed: " + t);
            return false;
        }
    }
}
