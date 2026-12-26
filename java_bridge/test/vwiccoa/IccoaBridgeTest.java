package vwiccoa;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.util.ArrayList;
import java.util.Dictionary;
import java.util.Hashtable;
import java.util.List;
import org.osgi.framework.BundleContext;
import org.osgi.framework.ServiceReference;
import org.osgi.framework.ServiceRegistration;
import de.vw.mib.asl.api.carplay.ASLCarPlayFactory;
import de.vw.mib.asl.framework.api.dsiproxy.DSIProxyInterceptor;
import de.vw.mib.asl.framework.internal.framework.ServiceManager;
import de.vw.mib.asl.framework.internal.framework.dsi.util.Utils;
import de.vw.mib.asl.internal.smartphoneintegration.common.SmartPhoneIntegrationGlobalProperyAccessor;
import de.vw.mib.configuration.FeatureFlagValueChangeReceiver;
import org.dsi.ifc.audio.DSIAudioManagement;
import org.dsi.ifc.audio.DSIAudioManagementListener;
import org.dsi.ifc.base.DSIListener;
import org.dsi.ifc.bluetooth.DSIBluetooth;
import org.dsi.ifc.bluetooth.DSIBluetoothListener;
import org.dsi.ifc.bluetooth.TrustedDevice;
import org.dsi.ifc.phonemanager.DSIPhoneManager;
import org.dsi.ifc.phonemanager.DSIPhoneManagerListener;
import org.dsi.ifc.phonemanager.Device;
import org.dsi.ifc.smartphoneintegration.DSISmartphoneIntegrationListener;

/**
 * Comprehensive host-side unit test suite for VWICCOABridge (Java 1.4).
 * Verifies:
 *   1. TouchZoneFilter (zero-stat cache, BigTile/Fullscreen dynamic rect, bottom bar y>=830 safety, 5-tap panic)
 *   2. UdpTouchForwarder (24B LE VWTP touch + -105 KEY_EVENT wire format over loopback UDP)
 *   3. SteeringKeyBridge (DSIKeyPanel ATTR_KEY2: voice <550ms short press -> 0x1FAB Bixby, >=550ms long press ignored,
 *      track next/prev, call accept/hangup, and real-CarPlay suppression)
 *   4. CarlifeNativeHost (9002 / "ICCOA CarLink" / "VW_ICCOA_VIRTUAL_59" / iccoa_native59_enable & disable flags,
 *      DSICarlife.postButtonEvent -> UDP -105)
 *   5. IccoaSupervisor (boot launch, PID idempotency, /tmp/iccoa_stop graceful SIGTERM, crash cooldown & 5/300s rate limit)
 */
public final class IccoaBridgeTest {
    private static int passed = 0;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("TEST FAILED: " + msg);
        }
        passed++;
    }

    private static int getLe32(byte[] b, int off) {
        return (b[off] & 0xFF)
            | ((b[off + 1] & 0xFF) << 8)
            | ((b[off + 2] & 0xFF) << 16)
            | ((b[off + 3] & 0xFF) << 24);
    }

    private static short getLe16(byte[] b, int off) {
        return (short) ((b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8));
    }

    private static File makeTempDir(String tag) throws Exception {
        File f = File.createTempFile("vwiccoa_" + tag + "_", "");
        f.delete();
        if (!f.mkdirs()) throw new RuntimeException("mkdir failed: " + f);
        return f;
    }

    private static void writeText(File f, String s) throws Exception {
        FileOutputStream fos = new FileOutputStream(f, false);
        try {
            fos.write(s.getBytes("UTF-8"));
        } finally {
            fos.close();
        }
    }

    private static String readText(File f) throws Exception {
        if (!f.exists()) return "";
        FileInputStream fis = new FileInputStream(f);
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try {
            byte[] buf = new byte[1024];
            int n;
            while ((n = fis.read(buf)) > 0) {
                bos.write(buf, 0, n);
            }
            return new String(bos.toByteArray(), "UTF-8");
        } finally {
            fis.close();
        }
    }

    private static int countLines(String s) {
        if (s == null || s.length() == 0) return 0;
        int cnt = 0;
        for (int i = 0; i < s.length(); i++) {
            if (s.charAt(i) == '\n') cnt++;
        }
        return cnt;
    }

    private static void deleteTree(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (int i = 0; i < children.length; i++) deleteTree(children[i]);
            }
        }
        f.delete();
    }

    private static void testTouchZoneAndBottomBar() throws Exception {
        File td = makeTempDir("zone");
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            TouchZoneFilter f = new TouchZoneFilter(td.getPath());
            long now = 100000L;

            // Default is OBSERVE ONLY
            f.refreshFlags();
            TouchZoneFilter.Decision d0 = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, now);
            check(d0.mode == TouchZoneFilter.MODE_OBSERVE && !d0.swallow, "default mode must be OBSERVE");

            // Arm intercept via /tmp/iccoa_probe_intercept
            writeText(new File(td, "iccoa_probe_intercept"), "1");
            f.refreshFlags();
            TouchZoneFilter.Decision d1 = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, now + 100L);
            check(d1.mode == TouchZoneFilter.MODE_INTERCEPT && d1.swallow, "inside zone press must swallow");
            check(d1.relX == 260 && d1.relY == 220, "rel coords inside default (240,80) zone");

            // End gesture
            f.decide(TouchZoneFilter.GESTURE_RELEASE, 0, 500, 300, now + 150L);

            // Bottom climate/seat bar (y >= 830) MUST ALWAYS pass through to OEM!
            TouchZoneFilter.Decision dBot = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 600, 880, now + 500L);
            check(!dBot.swallow && !dBot.inZone, "bottom climate bar y=880 must pass through");
            check(f.getBottomBarPassCount() >= 1, "bottom bar pass counted");

            // Dynamic rect clamping away from bottom climate bar
            f.setDynamicRect(true, 240, 80, 1680, 780);
            check(f.getZoneH() == 750, "dynamic rect bottom clamped to y=830 (h=750)");

            // 5-tap panic escape in top bar (y < 80)
            f.decide(TouchZoneFilter.GESTURE_RELEASE, 0, 600, 880, now + 520L);
            boolean panicked = false;
            for (int i = 0; i < 5; i++) {
                TouchZoneFilter.Decision dp = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 400, 30, now + 1000L + i * 200L);
                if (dp.panicDisarmedNow) panicked = true;
            }
            check(panicked, "5 rapid top-bar taps must trigger panic disarm");
            check(f.evaluateMode(now + 2500L) == TouchZoneFilter.MODE_OBSERVE, "after panic mode must be OBSERVE");
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testCrossUserEmergencyPanicFallback() throws Exception {
        File td = makeTempDir("panic_root");
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            File fIntercept = new File(td, "iccoa_probe_intercept");
            File fVideoActive = new File(td, "iccoa_video_active");
            long now = System.currentTimeMillis();

            // Simulate root-owned /tmp/iccoa_probe_intercept + /tmp/iccoa_video_active that 'java' cannot delete()
            writeText(fVideoActive, "1");
            writeText(fIntercept, "1");
            TouchZoneFilter f = new TouchZoneFilter(td.getPath());
            f.setForceDeleteFailForTest(true);
            f.refreshFlags();

            check(f.evaluateMode(now) == TouchZoneFilter.MODE_INTERCEPT, "armed before cross-user panic");
            check(!f.isEmergencyStopped(), "emergencyStopped false before panic");

            // Trigger 5 rapid top-bar taps
            boolean panicked = false;
            for (int i = 0; i < 5; i++) {
                TouchZoneFilter.Decision dp = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 25, now + 100L + i * 150L);
                if (dp.panicDisarmedNow) panicked = true;
            }
            check(panicked, "5-tap panic must fire even when delete() fails");
            check(fIntercept.exists(), "simulated root-owned iccoa_probe_intercept still exists on disk");
            check(f.isEmergencyStopped(), "in-memory emergencyStopped MUST latch true");
            check(f.evaluateMode(now + 1000L) == TouchZoneFilter.MODE_OBSERVE, "mode MUST stay OBSERVE immediately after panic");
            check("emergency_stopped".equals(f.describeBlockReason(now + 1000L)), "blockReason == emergency_stopped");

            // Simulate refreshFlags() AND root modifying mtime of iccoa_probe_intercept + refreshing video_active
            fIntercept.setLastModified(now + 5000L);
            fVideoActive.setLastModified(now + 5000L);
            f.refreshFlags();
            check(f.isEmergencyStopped(), "emergencyStopped MUST remain latched while video_active exists");
            check(f.evaluateMode(now + 5500L) == TouchZoneFilter.MODE_OBSERVE,
                "mode MUST stay OBSERVE even if root touches iccoa_probe_intercept mtime");
            TouchZoneFilter.Decision dAfter = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, now + 5600L);
            check(!dAfter.swallow && dAfter.mode == TouchZoneFilter.MODE_OBSERVE,
                "touch inside zone MUST NOT swallow while emergencyStopped");

            // Session ends: root removes iccoa_video_active and iccoa_probe_intercept
            fVideoActive.delete();
            fIntercept.delete();
            f.refreshFlags();
            check(!f.isEmergencyStopped(), "emergencyStopped MUST reset once video_active disappears");

            // New session starts: root creates video_active & probe_intercept -> intercept resumes cleanly!
            writeText(fVideoActive, "2");
            writeText(fIntercept, "2");
            fVideoActive.setLastModified(now + 10000L);
            fIntercept.setLastModified(now + 10000L);
            f.refreshFlags();
            check(f.evaluateMode(now + 10100L) == TouchZoneFilter.MODE_INTERCEPT,
                "intercept MUST re-enable cleanly on next session after video_active reset");

            // Also verify delete()-failure panic when video_active is absent (manual test mode)
            fVideoActive.delete();
            f.refreshFlags();
            panicked = false;
            for (int i = 0; i < 5; i++) {
                TouchZoneFilter.Decision dp = f.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 25, now + 11000L + i * 150L);
                if (dp.panicDisarmedNow) panicked = true;
            }
            check(panicked, "5-tap panic fires without video_active");
            check(f.isEmergencyStopped(), "emergencyStopped latches when delete() fails without video_active");
            fIntercept.setLastModified(now + 15000L);
            f.refreshFlags();
            check(f.evaluateMode(now + 15100L) == TouchZoneFilter.MODE_OBSERVE,
                "stays OBSERVE without video_active until intercept file removed");
            fIntercept.delete();
            f.refreshFlags();
            check(!f.isEmergencyStopped(), "emergencyStopped resets once intercept file removed");
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testUdpAndSteeringKeys() throws Exception {
        File td = makeTempDir("keys");
        DatagramSocket rx = new DatagramSocket(0);
        rx.setSoTimeout(1000);
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            udp.setPortForTest(rx.getLocalPort());
            TouchZoneFilter filter = new TouchZoneFilter(td.getPath());
            writeText(new File(td, "iccoa_probe_intercept"), "1");
            filter.refreshFlags();

            SteeringKeyBridge kb = new SteeringKeyBridge(null, null, null, filter, udp, 0L);
            Hashtable keys = new Hashtable();
            keys.put(new Integer(10), "KEY_MFW_PTT_ON");
            keys.put(new Integer(11), "KEY_MFW_PTT_CANCEL");
            keys.put(new Integer(20), "KEY_NEXT");
            keys.put(new Integer(21), "KEY_PREV");
            keys.put(new Integer(22), "KEY_MFW_HOOK");
            keys.put(new Integer(23), "KEY_MFW_HANGUP");
            keys.put(new Integer(24), "KEY_PLAYPAUSE");
            Hashtable ksts = new Hashtable();
            ksts.put(new Integer(1), "KST_PRESSED");
            ksts.put(new Integer(2), "KST_RELEASED");
            ksts.put(new Integer(3), "KST_LONGPRESSED");
            kb.setConstNamesForTest(keys, ksts);

            // 1. Voice short press (280ms < 550ms) -> Bixby VR_START (0x1FAB)
            kb.handleKey2(5, 10, 1, 0, 1, 10000L);
            kb.handleKey2(5, 10, 2, 0, 1, 10280L);

            byte[] buf = new byte[24];
            DatagramPacket pkt = new DatagramPacket(buf, buf.length);
            rx.receive(pkt);
            check(pkt.getLength() == 24, "UDP packet must be 24B");
            check(getLe32(buf, 0) == UdpTouchForwarder.MAGIC, "magic VWTP");
            check(getLe32(buf, 4) == UdpTouchForwarder.TYPE_CTRL_KEY_EVENT, "type == -105");
            check(getLe32(buf, 8) == UdpTouchForwarder.KEY_ACTION_CLICK, "action == CLICK(2)");
            check(getLe32(buf, 12) == UdpTouchForwarder.KEYCODE_ICCOA_VR_START, "keycode == 0x1FAB");
            check(getLe32(buf, 16) == UdpTouchForwarder.KEY_SOURCE_DSIKEYPANEL, "source == DSIKeyPanel(1)");
            check(getLe16(buf, 20) == 280, "press duration p1 == 280ms");

            // 2. Voice long press (620ms >= 550ms) -> MUST be ignored!
            long beforeSent = udp.getKeySentCount();
            kb.handleKey2(5, 10, 1, 0, 1, 20000L);
            kb.handleKey2(5, 10, 2, 0, 1, 20620L);
            check(udp.getKeySentCount() == beforeSent, "voice press >=550ms must NOT fire Bixby");
            check(kb.getVoiceLongIgnored() == 1, "voiceLongIgnored == 1");

            // 3. Voice with KST_LONGPRESSED even if release <550ms -> MUST be ignored!
            kb.handleKey2(5, 10, 1, 0, 1, 30000L);
            kb.handleKey2(5, 10, 3, 0, 1, 30400L);
            kb.handleKey2(5, 10, 2, 0, 1, 30450L);
            check(udp.getKeySentCount() == beforeSent, "KST_LONGPRESSED voice must be ignored");

            // 4. Next / Prev / Call Accept / Hangup / PlayPause
            int[][] seq = new int[][] {
                { 20, UdpTouchForwarder.KEYCODE_MEDIA_NEXT },
                { 21, UdpTouchForwarder.KEYCODE_MEDIA_PREVIOUS },
                { 22, UdpTouchForwarder.KEYCODE_CALL },
                { 23, UdpTouchForwarder.KEYCODE_ENDCALL },
                { 24, UdpTouchForwarder.KEYCODE_MEDIA_PLAY_PAUSE },
            };
            for (int i = 0; i < seq.length; i++) {
                kb.handleKey2(5, seq[i][0], 1, 0, 1, 40000L + i * 100L);
                rx.receive(pkt);
                check(getLe32(buf, 4) == UdpTouchForwarder.TYPE_CTRL_KEY_EVENT, "key pkt type -105");
                check(getLe32(buf, 12) == seq[i][1], "mapped keycode " + seq[i][1]);
            }

            // 5. Touch-off emergency switch suppresses key forwarding
            writeText(new File(td, "iccoa_touch_off"), "1");
            filter.refreshFlags();
            long beforeOff = udp.getKeySentCount();
            kb.handleKey2(5, 20, 1, 0, 1, 50000L);
            check(udp.getKeySentCount() == beforeOff, "iccoa_touch_off must block key forwarding");

            udp.close();
        } finally {
            rx.close();
            deleteTree(td);
        }
    }

    private static void testNativeHostIdentityAndFlags() throws Exception {
        File td = makeTempDir("native59");
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            check(CarlifeNativeHost.VIRTUAL_DEVICE_ID == 9002, "VIRTUAL_DEVICE_ID must be 9002");
            check("ICCOA CarLink".equals(CarlifeNativeHost.VIRTUAL_DEVICE_NAME), "VIRTUAL_DEVICE_NAME must be ICCOA CarLink");
            check("VW_ICCOA_VIRTUAL_59".equals(CarlifeNativeHost.VIRTUAL_DEVICE_ADDR), "VIRTUAL_DEVICE_ADDR must be VW_ICCOA_VIRTUAL_59");

            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            CarlifeNativeHost host = new CarlifeNativeHost(null, null, udp, td.getPath());
            host.poll(1000L, false);
            check("idle".equals(host.getStateSummary()), "idle when iccoa_native59_enable absent");

            writeText(new File(td, "iccoa_native59_disable"), "1");
            host.poll(2000L, false);
            check("disabled_by_flag".equals(host.getStateSummary()), "Fuse 1 iccoa_native59_disable must disable host");

            // Test DSICarlife.postButtonEvent reflection dispatch -> UDP -105 (source=2)
            DatagramSocket rx = new DatagramSocket(0);
            rx.setSoTimeout(1000);
            try {
                udp.setPortForTest(rx.getLocalPort());
                java.lang.reflect.Method m = CarlifeNativeHost.class.getDeclaredMethod(
                    "handleCarlifeInbound", new Class[] { String.class, Object[].class });
                m.setAccessible(true);
                m.invoke(host, new Object[] { "postButtonEvent", new Object[] { new Integer(4), new Integer(0) } });
                byte[] buf = new byte[24];
                DatagramPacket pkt = new DatagramPacket(buf, buf.length);
                rx.receive(pkt);
                check(getLe32(buf, 0) == UdpTouchForwarder.MAGIC, "postButtonEvent magic");
                check(getLe32(buf, 4) == UdpTouchForwarder.TYPE_CTRL_KEY_EVENT, "postButtonEvent type -105");
                check(getLe32(buf, 8) == UdpTouchForwarder.KEY_ACTION_DOWN, "postButtonEvent action DOWN");
                check(getLe32(buf, 12) == UdpTouchForwarder.KEYCODE_ICCOA_VR_START, "BUTTON_VOICE -> VR_START");
                check(getLe32(buf, 16) == UdpTouchForwarder.KEY_SOURCE_DSICARLIFE, "source == DSICarlife(2)");
                check(host.getButtonEventsForwarded() == 1L, "buttonEventsForwarded == 1");
            } finally {
                rx.close();
            }

            // Test BigTile <-> Fullscreen crop & showDisplayables tracking in HmiViewProbe
            HmiViewProbe probe = new HmiViewProbe(null, td.getPath(), 0L);
            probe.handleShowDisplayables(new int[] { 16, 59 });
            check(probe.isDisplay59Visible(), "display 59 visible");
            probe.handleSetCropping59(240, 80, 1152, 515, 1000L);
            check(probe.getViewState59() == UdpTouchForwarder.VIEW_STATE_BIGTILE, "1152x515 -> BIGTILE");
            // Sliver animation frame (<600w) must be filtered out
            probe.handleSetCropping59(240, 80, 314, 515, 1050L);
            check(probe.getCrop59W() == 1152, "sliver 314x515 filtered");
            probe.handleSetCropping59(240, 80, 1672, 748, 1200L);
            check(probe.getViewState59() == UdpTouchForwarder.VIEW_STATE_FULLSCREEN, "1672x748 -> FULLSCREEN");
            probe.handleShowDisplayables(new int[] { 16 });
            check(!probe.isDisplay59Visible(), "display 59 hidden when removed");
            udp.close();
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testIdleRealCarPlayProbeAndDisconnectRecovery() throws Exception {
        File td = makeTempDir("idle_cp");
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());

            TouchZoneFilter filter = new TouchZoneFilter(td.getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            CarlifeNativeHost host = new CarlifeNativeHost(null, null, udp, td.getPath());
            TouchProbeManager mgr = new TouchProbeManager(
                null, filter, udp, null, host, null, null, td.getPath(), 0L, 200L
            );

            // Idle state (NO iccoa_native59_enable file!): real CarPlay devId=1, connState=STARTED(2)
            ASLCarPlayFactory.carPlayActive = false;
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(1, "iPhone", "AA:BB:CC:DD");
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;

            mgr.pollRuntimeSwitches(1000L);
            check("idle".equals(host.getStateSummary()), "must stay idle without iccoa_native59_enable");
            check(!host.isActive(), "must NOT activate virtual host in idle read-only probe");
            check(host.isRealDeviceBusy(), "idle real CarPlay (devId=1, connState=2) MUST report real_carplay_busy=true");
            check(host.getRealBusyDevId() == 1, "realBusyDevId == 1");
            check("spi_accessor".equals(host.getRealBusySource()), "realBusySource == spi_accessor");
            check(host.getSpiConnState() == 2, "spiConnState == 2");

            String snap1 = readText(stateFile);
            check(snap1.indexOf("version=1.9.3\n") >= 0, "state snapshot version=1.9.3");
            check(snap1.indexOf("real_carplay_busy=true\n") >= 0, "state snapshot real_carplay_busy=true");
            check(snap1.indexOf("real_carplay_src=spi_accessor\n") >= 0, "state snapshot real_carplay_src=spi_accessor");
            check(snap1.indexOf("spi_conn_state=2\n") >= 0, "state snapshot spi_conn_state=2");
            check(snap1.getBytes("UTF-8").length < 1400, "state snapshot stays compact (<1400 B)");

            // Verify throttle: within 1500ms window, accessor is not re-polled
            int callsAfterFirst = SmartPhoneIntegrationGlobalProperyAccessor.connStateCalls;
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED;
            mgr.pollRuntimeSwitches(1600L); // +600ms < 1500ms
            check(SmartPhoneIntegrationGlobalProperyAccessor.connStateCalls == callsAfterFirst,
                "idle probe must be throttled inside 1500ms window");
            check(host.isRealDeviceBusy(), "cached busy state preserved inside throttle window");

            // After disconnect: stale devId=1 object STILL remains in accessor, but connState=0 (DISCONNECTED)
            // After throttle interval (>=1500ms), real_carplay_busy MUST drop back to false!
            mgr.pollRuntimeSwitches(2600L); // +1600ms >= 1500ms
            check(!host.isRealDeviceBusy(),
                "stale devId=1 with connState=0 MUST auto-recover to real_carplay_busy=false");
            check("none".equals(host.getRealBusySource()), "realBusySource reset to none after disconnect");
            check(host.getSpiConnState() == 0, "spiConnState updated to 0");

            String snap2 = readText(stateFile);
            check(snap2.indexOf("real_carplay_busy=false\n") >= 0, "state snapshot real_carplay_busy=false");
            check(snap2.indexOf("real_carplay_src=none\n") >= 0, "state snapshot real_carplay_src=none");
            check(snap2.indexOf("spi_conn_state=0\n") >= 0, "state snapshot spi_conn_state=0");

            // STOPPED(3) with stale devId=1 must ALSO remain false
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STOPPED;
            mgr.pollRuntimeSwitches(4200L);
            check(!host.isRealDeviceBusy(), "stale devId=1 with connState=STOPPED(3) MUST stay false");
            check(host.getSpiConnState() == 3, "spiConnState == 3");

            // CONNECTED(1) with real devId=1 reports true again
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_CONNECTED;
            mgr.pollRuntimeSwitches(5800L);
            check(host.isRealDeviceBusy(), "devId=1 with connState=CONNECTED(1) reports true");
            check(host.getSpiConnState() == 1, "spiConnState == 1");

            // ASLCarPlayServices returning TRUE immediately reports asl_carplay even if SPIAccessor is DISCONNECTED
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED;
            ASLCarPlayFactory.carPlayActive = true;
            mgr.pollRuntimeSwitches(7500L);
            check(host.isRealDeviceBusy(), "ASLCarPlayServices=true MUST report real_carplay_busy=true");
            check("asl_carplay".equals(host.getRealBusySource()), "realBusySource == asl_carplay");
            String snap3 = readText(stateFile);
            check(snap3.indexOf("real_carplay_busy=true\n") >= 0, "state snapshot busy=true from ASL");
            check(snap3.indexOf("real_carplay_src=asl_carplay\n") >= 0, "state snapshot src=asl_carplay");

            udp.close();
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testVirtualDevices9001And9002Excluded() throws Exception {
        File td = makeTempDir("virt_excl");
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            CarlifeNativeHost host = new CarlifeNativeHost(null, null, udp, td.getPath());

            ASLCarPlayFactory.carPlayActive = false;

            // 1. VWScrcpyBridge virtual device 9001 in STARTED(2) -> MUST be excluded!
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(9001, "Scrcpy", "VW_SCRCPY_VIRTUAL_59");
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;
            host.poll(1000L, false);
            check(!host.isRealDeviceBusy(), "virtual device 9001 (Scrcpy) in connState=2 MUST be excluded");
            check("none".equals(host.getRealBusySource()), "9001 excluded -> src=none");
            check(host.getSpiConnState() == 2, "spiConnState still observed as 2");

            // 2. VWICCOABridge virtual device 9002 in STARTED(2) -> MUST be excluded!
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(9002, "ICCOA CarLink", "VW_ICCOA_VIRTUAL_59");
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;
            host.poll(3000L, false);
            check(!host.isRealDeviceBusy(), "virtual device 9002 (ICCOA) in connState=2 MUST be excluded");
            check("none".equals(host.getRealBusySource()), "9002 excluded -> src=none");

            // 3. curDev == null + connState=2, but tempDsiDevicelist has ONLY virtual 9001 -> excluded!
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice = null;
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[] {
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(9001, "Scrcpy", "VW_SCRCPY_VIRTUAL_59")
            };
            host.poll(5000L, false);
            check(!host.isRealDeviceBusy(), "curDev=null with only virtual 9001 in tempList MUST be excluded");

            // 4. curDev == null + connState=1, tempDsiDevicelist has real device 0 -> detected as real busy!
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_CONNECTED;
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[] {
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(0, "RealCarPlay", "11:22:33:44")
            };
            host.poll(7000L, false);
            check(host.isRealDeviceBusy(), "curDev=null + connState=1 with real device in tempList MUST report busy");
            check("spi_accessor".equals(host.getRealBusySource()), "detected via spi_accessor");

            udp.close();
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testAslCarPlayExceptionFallbackNoSpam() throws Exception {
        File td = makeTempDir("asl_fb");
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());

            // Case A (v1.6 P1-4): Boot-time transient NullPointerException MUST NOT permanently disable
            // ASLCarPlayServices; backs off for 10000ms without spam, then recovers & resets failure count!
            ASLCarPlayFactory.throwNpeOnIsActive = true;
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(2, "WirelessiPhone", "DE:AD:BE:EF");
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;

            CarlifeNativeHost host1 = new CarlifeNativeHost(null, null, udp, td.getPath());
            host1.poll(1000L, false);
            check(!host1.isAslProbeDisabled(),
                "first transient NullPointerException MUST NOT permanently disable ASL probe");
            check(host1.getAslTransientFailures() == 1, "aslTransientFailures == 1 after first NPE");
            check(host1.isRealDeviceBusy(), "must gracefully fall back to SPIAccessor during cooldown");
            check("spi_accessor".equals(host1.getRealBusySource()), "fallback source == spi_accessor");
            check(ASLCarPlayFactory.isActiveCalls == 1, "isCarPlayActive called once before cooldown");
            int logLinesAfterFirstNpe = countLines(readText(logFile));

            // Inside 10000ms cooldown window: ZERO ASL retries and ZERO log spam!
            host1.poll(3000L, false);
            host1.poll(6000L, false);
            host1.poll(9000L, false);
            check(ASLCarPlayFactory.isActiveCalls == 1,
                "ASL probe MUST NOT re-invoke inside 10000ms cooldown window");
            check(countLines(readText(logFile)) == logLinesAfterFirstNpe,
                "zero log spam inside 10000ms cooldown window");

            // After 10000ms cooldown, HMI finishes boot -> NPE clears, CarPlay active via ASL only!
            ASLCarPlayFactory.throwNpeOnIsActive = false;
            ASLCarPlayFactory.carPlayActive = true;
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED;
            host1.poll(11000L, false); // +10000ms since 1000L
            check(ASLCarPlayFactory.isActiveCalls == 2, "ASL probe retried after 10000ms cooldown");
            check(!host1.isAslProbeDisabled(), "ASL probe stays enabled after recovery");
            check(host1.getAslTransientFailures() == 0, "transient failure count MUST reset to 0 on success");
            check(host1.isRealDeviceBusy(), "recovered ASL probe detects active CarPlay");
            check("asl_carplay".equals(host1.getRealBusySource()), "recovered source == asl_carplay");

            // Subsequent inactive report works cleanly
            ASLCarPlayFactory.carPlayActive = false;
            host1.poll(13000L, false);
            check(!host1.isRealDeviceBusy() && "none".equals(host1.getRealBusySource()),
                "recovered ASL probe reports inactive when CarPlay ends");

            // Case B (v1.7): 5 consecutive transient failures (10s apart) switch to silent 30s slow retry
            // (NEVER permanently self-destruct!) and auto-recover once ASL initializes!
            ASLCarPlayFactory.reset();
            ASLCarPlayFactory.throwNpeOnIsActive = true;
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;

            CarlifeNativeHost host2 = new CarlifeNativeHost(null, null, udp, td.getPath());
            for (int k = 1; k <= 4; k++) {
                host2.poll(1000L + (k - 1) * 10000L, false);
                check(!host2.isAslProbeDisabled(), "not permanently disabled after transient failure #" + k);
                check(host2.getAslTransientFailures() == k, "transient failures == " + k);
                check(host2.isRealDeviceBusy() && "spi_accessor".equals(host2.getRealBusySource()),
                    "SPIAccessor fallback works on transient failure #" + k);
            }
            // 5th consecutive failure enters silent 30s slow retry (NOT permanent disable!)
            host2.poll(41000L, false);
            check(!host2.isAslProbeDisabled(), "5th transient failure MUST NOT permanently disable ASL probe in v1.7");
            check(host2.getAslTransientFailures() == 5, "aslTransientFailures == 5");
            check(ASLCarPlayFactory.isActiveCalls == 5, "called 5 times before entering 30s slow retry");
            int logLinesAfter5x = countLines(readText(logFile));

            // Inside 30s slow-retry cooldown (41s..69s): ZERO ASL invocations and ZERO log spam
            host2.poll(55000L, false);
            host2.poll(69000L, false);
            check(ASLCarPlayFactory.isActiveCalls == 5, "ASL probe respects 30s slow-retry cooldown");
            check(countLines(readText(logFile)) == logLinesAfter5x,
                "steady-state polls inside 30s slow-retry MUST NOT spam log");

            // At +30s (71s, >=1500ms past 69s): 6th attempt silently retries & fails -> still ZERO new log lines!
            host2.poll(71000L, false);
            check(ASLCarPlayFactory.isActiveCalls == 6, "ASL probe retried after 30s slow cooldown");
            check(host2.getAslTransientFailures() == 6, "aslTransientFailures == 6");
            check(countLines(readText(logFile)) == logLinesAfter5x,
                "6th transient failure in slow retry MUST stay completely silent (zero log spam)");

            // SPIAccessor disconnect recovery continues to work cleanly while in slow retry
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED;
            host2.poll(85000L, false);
            check(!host2.isRealDeviceBusy(), "SPIAccessor fallback still recovers to false after disconnect");
            check(ASLCarPlayFactory.isActiveCalls == 6, "still inside 30s slow cooldown at 85s");

            // At +30s after 71s (101s): HMI CarPlay ASL finally initialized -> auto-recovers!
            ASLCarPlayFactory.throwNpeOnIsActive = false;
            ASLCarPlayFactory.carPlayActive = true;
            host2.poll(101000L, false);
            check(ASLCarPlayFactory.isActiveCalls == 7, "ASL retried at 101s and succeeded");
            check(!host2.isAslProbeDisabled(), "ASL remains enabled");
            check(host2.getAslTransientFailures() == 0, "transient failures reset to 0 on recovery");
            check(host2.isRealDeviceBusy() && "asl_carplay".equals(host2.getRealBusySource()),
                "ASL probe auto-recovered after >5 transient failures");

            // Case C: Permanent ClassNotFoundException MUST immediately disable on 1st attempt with zero spam!
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;
            CarlifeNativeHost host3 = new CarlifeNativeHost(null, null, udp, td.getPath());
            host3.setAslFactoryClassNameForTest("de.vw.mib.asl.api.carplay.MissingASLCarPlayFactory");
            host3.poll(1000L, false);
            check(host3.isAslProbeDisabled(),
                "ClassNotFoundException MUST immediately permanently disable ASL probe on 1st attempt");
            check(host3.isRealDeviceBusy() && "spi_accessor".equals(host3.getRealBusySource()),
                "ClassNotFoundException falls back cleanly to SPIAccessor");
            int logLinesAfterCnfe = countLines(readText(logFile));
            host3.poll(15000L, false);
            host3.poll(30000L, false);
            check(countLines(readText(logFile)) == logLinesAfterCnfe,
                "zero log spam after ClassNotFoundException immediate disable");

            // Case D: Permanent NoSuchMethodException & NoClassDefFoundError MUST immediately disable on 1st attempt!
            CarlifeNativeHost host4 = new CarlifeNativeHost(null, null, udp, td.getPath());
            host4.setAslFactoryClassNameForTest("java.lang.Object");
            host4.poll(1000L, false);
            check(host4.isAslProbeDisabled(),
                "NoSuchMethodException MUST immediately permanently disable ASL probe");

            ASLCarPlayFactory.reset();
            ASLCarPlayFactory.throwNoClassDefOnGetApi = true;
            CarlifeNativeHost host5 = new CarlifeNativeHost(null, null, udp, td.getPath());
            host5.poll(1000L, false);
            check(host5.isAslProbeDisabled(),
                "NoClassDefFoundError MUST immediately permanently disable ASL probe");
            check(ASLCarPlayFactory.getApiCalls == 1, "NoClassDefFoundError invoked exactly once");
            int logLinesAfterNcdf = countLines(readText(logFile));
            host5.poll(15000L, false);
            check(ASLCarPlayFactory.getApiCalls == 1, "NoClassDefFoundError never retried");
            check(countLines(readText(logFile)) == logLinesAfterNcdf, "zero spam after NoClassDefFoundError");

            udp.close();
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static List drainUdpPackets(DatagramSocket rx) throws Exception {
        List list = new ArrayList();
        byte[] buf = new byte[24];
        while (true) {
            DatagramPacket pkt = new DatagramPacket(buf, buf.length);
            try {
                rx.receive(pkt);
                if (pkt.getLength() == 24 && getLe32(buf, 0) == UdpTouchForwarder.MAGIC) {
                    list.add(new int[] {
                        getLe32(buf, 4),
                        getLe32(buf, 8),
                        getLe32(buf, 12),
                        getLe32(buf, 16),
                        getLe16(buf, 20),
                        getLe16(buf, 22)
                    });
                }
            } catch (SocketTimeoutException e) {
                break;
            }
        }
        return list;
    }

    private static boolean hasUdpPacket(List pkts, int type, int g1) {
        for (int i = 0; i < pkts.size(); i++) {
            int[] p = (int[]) pkts.get(i);
            if (p[0] == type && p[1] == g1) return true;
        }
        return false;
    }

    private static boolean hasAnyUdpType(List pkts, int type) {
        for (int i = 0; i < pkts.size(); i++) {
            int[] p = (int[]) pkts.get(i);
            if (p[0] == type) return true;
        }
        return false;
    }

    private static final class FakeEsamDiagService {
        final List visible = new ArrayList();
        public List getVisibleEsamMembers() {
            return visible;
        }
    }

    private static final class FakePopupStackManager {
        boolean touchThrough = true;
        String upmostPopup = null;
        public boolean isTouchThrough() { return touchThrough; }
        public String getNameOfUpmostPopupViewHandler() { return upmostPopup; }
    }

    private static final class FakePowerTarget {
        boolean rvcOpsIsActive = false;
        boolean climaContextIsActive = false;
    }

    private static final class FakeSpiNotifListener {
        final List connStates = new ArrayList();
        int discoveredCalls = 0;
        public void updateDeviceConnectionState(int devId, int state, int method, int valid) {
            connStates.add(new Integer(state));
        }
        public void updateDiscoveredDevices(Object devs, int valid) {
            discoveredCalls++;
        }
    }

    private static final class FakeCarlifeNotifListener {
        int videoAvailableCalls = 0;
        boolean lastVideoAvailable = false;
        public void updateVideoAvailable(boolean available, int valid) {
            videoAvailableCalls++;
            lastVideoAvailable = available;
        }
    }

    private static void testPopupOverlayDecoupledFromViewOccluded() throws Exception {
        File td = makeTempDir("popup_decouple");
        DatagramSocket rx = new DatagramSocket(0);
        rx.setSoTimeout(40);
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());

            FakeEsamDiagService esamDiag = new FakeEsamDiagService();
            FakePopupStackManager psm = new FakePopupStackManager();
            FakePowerTarget pwrTarget = new FakePowerTarget();
            FakeBundleContext ctx = new FakeBundleContext();
            ctx.putService(HmiViewProbe.ESAM_DIAG_SVC, esamDiag);
            ctx.putService(HmiViewProbe.POPUP_STACK_SVC, psm);
            ctx.putService(HmiViewProbe.POWER_TARGET_SVC, pwrTarget);

            TouchZoneFilter filter = new TouchZoneFilter(td.getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            udp.setPortForTest(rx.getLocalPort());
            HmiViewProbe hmiProbe = new HmiViewProbe(ctx, td.getPath(), 0L);
            CarlifeNativeHost host = new CarlifeNativeHost(ctx, hmiProbe, udp, td.getPath());
            TouchProbeManager mgr = new TouchProbeManager(
                ctx, filter, udp, hmiProbe, host, null, null, td.getPath(), 0L, 200L
            );

            // Wire HmiViewProbe services synchronously and simulate active NATIVE59 Fullscreen [16, 59]
            hmiProbe.run();
            Field fActive = CarlifeNativeHost.class.getDeclaredField("active");
            fActive.setAccessible(true);
            fActive.set(host, Boolean.TRUE);
            Field fConfirmed = CarlifeNativeHost.class.getDeclaredField("display59Confirmed");
            fConfirmed.setAccessible(true);
            fConfirmed.set(host, Boolean.TRUE);

            writeText(new File(td, "iccoa_probe_intercept"), "1");
            filter.refreshFlags();

            hmiProbe.handleSetCropping59(240, 80, 1672, 748, 1000L);
            hmiProbe.handleShowDisplayables(new int[] { 16, 59 });
            List initPkts = drainUdpPackets(rx);
            check(hasUdpPacket(initPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_FULLSCREEN),
                "initial NATIVE59 [16,59] emits VIEW_RECT(1)");
            check(!mgr.isViewOccluded() && !mgr.isTouchSuspended(),
                "initial NATIVE59 fullscreen has viewOccluded=false & touchSuspended=false");

            TouchZoneFilter.Decision dBefore = filter.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, 1100L);
            check(dBefore.mode == TouchZoneFilter.MODE_INTERCEPT && dBefore.swallow,
                "touch swallowed normally before popup");
            filter.decide(TouchZoneFilter.GESTURE_RELEASE, 0, 500, 300, 1120L);

            // 1. EsamMember.Popups.Medium appears while native59 [16,59] stays visible underneath:
            //    MUST suspend touch (pass through to popup) & send RELEASE_ALL, MUST NOT send VIEW_RECT(0)!
            esamDiag.visible.add("EsamMember.Popups.Medium");
            hmiProbe.pollOverlayAndPopupState();
            List popupPkts = drainUdpPackets(rx);
            check(hmiProbe.isFloatingOverlayActive(),
                "EsamMember.Popups.Medium classified as floatingOverlayActive");
            check(!hmiProbe.isOverlayOccluded(),
                "EsamMember.Popups.Medium MUST NOT set fullOverlayOccluded");
            check(mgr.isTouchSuspended(),
                "EsamMember.Popups.Medium MUST set touchSuspended=true");
            check(!mgr.isViewOccluded(),
                "EsamMember.Popups.Medium MUST keep viewOccluded=false");
            check("esam:EsamMember.Popups.Medium".equals(filter.getOverlayReason()),
                "overlayReason reports esam:EsamMember.Popups.Medium");
            check(hasAnyUdpType(popupPkts, UdpTouchForwarder.TYPE_CTRL_RELEASE_ALL),
                "touch suspension sends TYPE_CTRL_RELEASE_ALL so finger never sticks");
            check(!hasUdpPacket(popupPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_HIDDEN_OR_OCCLUDED),
                "EsamMember.Popups.Medium MUST NEVER send VIEW_RECT(0)!");
            check(!hasAnyUdpType(popupPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT),
                "EsamMember.Popups.Medium emits zero VIEW_RECT changes");

            TouchZoneFilter.Decision dDuringPopup = filter.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, 1500L);
            check(dDuringPopup.mode == TouchZoneFilter.MODE_OBSERVE && !dDuringPopup.swallow,
                "touch MUST pass through to OEM popup during EsamMember.Popups.Medium");

            // 2. EsamMember.Popups.Medium dismissed -> touch intercept resumes cleanly, still zero VIEW_RECT(0)
            esamDiag.visible.clear();
            hmiProbe.pollOverlayAndPopupState();
            List clearPkts = drainUdpPackets(rx);
            check(!mgr.isTouchSuspended() && !mgr.isViewOccluded(),
                "dismissing EsamMember.Popups.Medium clears touchSuspended");
            check(!hasAnyUdpType(clearPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT),
                "dismissing floating popup emits zero VIEW_RECT transitions");
            TouchZoneFilter.Decision dAfterPopup = filter.decide(TouchZoneFilter.GESTURE_PRESS, 1, 500, 300, 2000L);
            check(dAfterPopup.mode == TouchZoneFilter.MODE_INTERCEPT && dAfterPopup.swallow,
                "touch intercept resumes immediately after popup dismissal");
            filter.decide(TouchZoneFilter.GESTURE_RELEASE, 0, 500, 300, 2020L);

            // 3. Blocking PopupStackManager popup & Climate overlay also suspend touch without VIEW_RECT(0)
            psm.touchThrough = false;
            psm.upmostPopup = "PoVolumeToast";
            hmiProbe.pollOverlayAndPopupState();
            List psmPkts = drainUdpPackets(rx);
            check(mgr.isTouchSuspended() && !mgr.isViewOccluded(),
                "PopupStackManager blocking popup suspends touch only, never viewOccluded");
            check(!hasUdpPacket(psmPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_HIDDEN_OR_OCCLUDED),
                "PopupStackManager popup MUST NEVER send VIEW_RECT(0)");
            psm.touchThrough = true;
            psm.upmostPopup = null;
            hmiProbe.pollOverlayAndPopupState();
            drainUdpPackets(rx);

            // 4. Truly leaving CarLink view (showDisplayables removes cid=59) -> MUST send VIEW_RECT(0)!
            hmiProbe.handleShowDisplayables(new int[] { 16 });
            List leavePkts = drainUdpPackets(rx);
            check(mgr.isViewOccluded() && mgr.isTouchSuspended(),
                "removing cid=59 from showDisplayables sets viewOccluded=true & touchSuspended=true");
            check(hasUdpPacket(leavePkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_HIDDEN_OR_OCCLUDED),
                "leaving CarLink view (cid=59 removed) MUST emit VIEW_RECT(0)");

            // 5. Returning to CarLink view (showDisplayables restores [16, 59]) -> emits VIEW_RECT(1)
            hmiProbe.handleShowDisplayables(new int[] { 16, 59 });
            List retPkts = drainUdpPackets(rx);
            check(!mgr.isViewOccluded() && !mgr.isTouchSuspended(),
                "restoring [16, 59] clears viewOccluded & touchSuspended");
            check(hasUdpPacket(retPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_FULLSCREEN),
                "returning to CarLink view emits VIEW_RECT(1)");

            // 6. Reverse camera (rvcOpsIsActive=true) & EsamMember.Parking.ParkingActive -> MUST send VIEW_RECT(0)!
            pwrTarget.rvcOpsIsActive = true;
            hmiProbe.pollOverlayAndPopupState();
            List rvcPkts = drainUdpPackets(rx);
            check(mgr.isViewOccluded() && mgr.isTouchSuspended(),
                "rvcOpsIsActive=true sets viewOccluded=true & touchSuspended=true");
            check(hasUdpPacket(rvcPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_HIDDEN_OR_OCCLUDED),
                "reverse camera MUST emit VIEW_RECT(0)");
            pwrTarget.rvcOpsIsActive = false;
            hmiProbe.pollOverlayAndPopupState();
            List rvcEndPkts = drainUdpPackets(rx);
            check(hasUdpPacket(rvcEndPkts, UdpTouchForwarder.TYPE_CTRL_VIEW_RECT,
                UdpTouchForwarder.VIEW_STATE_FULLSCREEN),
                "exiting reverse camera restores VIEW_RECT(1)");

            // 7. Verify P2 fixes: MirrorLinkHider.reboundFollowupDueMs is volatile & deactivate() avoids NO_VIDEO flash
            Field fReboundDue = MirrorLinkHider.class.getDeclaredField("reboundFollowupDueMs");
            check(Modifier.isVolatile(fReboundDue.getModifiers()),
                "MirrorLinkHider.reboundFollowupDueMs MUST be volatile (ARMv7 64-bit safety)");

            FakeSpiNotifListener fakeSpi = new FakeSpiNotifListener();
            FakeCarlifeNotifListener fakeCl = new FakeCarlifeNotifListener();
            Field fSpiNotif = CarlifeNativeHost.class.getDeclaredField("spiNotifListener");
            fSpiNotif.setAccessible(true);
            fSpiNotif.set(host, fakeSpi);
            Field fClNotif = CarlifeNativeHost.class.getDeclaredField("carlifeNotifListener");
            fClNotif.setAccessible(true);
            fClNotif.set(host, fakeCl);
            Method mDeact = CarlifeNativeHost.class.getDeclaredMethod("deactivate", new Class[] { String.class });
            mDeact.setAccessible(true);
            mDeact.invoke(host, new Object[] { "flag_removed" });
            check(fakeCl.videoAvailableCalls == 0,
                "deactivate() MUST NOT send updateVideoAvailable(false) while STARTED (prevents NO_VIDEO flash)");
            check(fakeSpi.connStates.size() == 2
                && ((Integer) fakeSpi.connStates.get(0)).intValue() == CarlifeNativeHost.DEVICECONNECTIONSTATE_STOPPED
                && ((Integer) fakeSpi.connStates.get(1)).intValue() == CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED,
                "deactivate() pushes STOPPED -> DISCONNECTED directly");

            hmiProbe.stop();
            udp.close();
        } finally {
            rx.close();
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static final class FakeProcess extends Process {
        private final int exitCode;
        FakeProcess(int exitCode) { this.exitCode = exitCode; }
        public OutputStream getOutputStream() { return new ByteArrayOutputStream(); }
        public InputStream getInputStream() { return new ByteArrayInputStream(new byte[0]); }
        public InputStream getErrorStream() { return new ByteArrayInputStream(new byte[0]); }
        public int waitFor() { return exitCode; }
        public int exitValue() { return exitCode; }
        public void destroy() {}
    }

    private static void testSupervisorWatchdogAndRateLimit() throws Exception {
        File td = makeTempDir("sup");
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            File bin = new File(td, "touareg_iccoacd");
            File script = new File(td, "start_iccoacd.sh");
            File disable = new File(td, "disable");
            File stopFlag = new File(td, "iccoa_stop");
            File pidFile = new File(td, "iccoa_daemon.pid");
            File procDir = new File(td, "proc");
            procDir.mkdirs();
            writeText(bin, "#!/bin/sh\n");

            final List cmds = new ArrayList();
            IccoaSupervisor.ProcessRunner mockRunner = new IccoaSupervisor.ProcessRunner() {
                public Process exec(String[] cmd) {
                    cmds.add(cmd[cmd.length - 1]);
                    return new FakeProcess(0);
                }
            };

            IccoaSupervisor sup = new IccoaSupervisor(
                bin, script, disable, stopFlag, pidFile, procDir,
                "/bin/ksh", new File(td, "launch.log").getPath(),
                0L, 100L, 1000L, mockRunner
            );

            // 1. First tick launches daemon
            long t = 100000L;
            check(sup.tick(t), "tick 1 must launch daemon");
            check(sup.getTotalLaunches() == 1, "launch count == 1");
            check(((String) cmds.get(0)).indexOf("touareg_iccoacd") >= 0, "cmd invokes touareg_iccoacd");

            // 2. Simulate live PID in /proc/4321 -> watchdog sees running, does NOT relaunch
            writeText(pidFile, "4321\n");
            File p4321 = new File(procDir, "4321");
            p4321.mkdirs();
            check(!sup.tick(t + 5000L), "running daemon must not relaunch");
            check("running(pid=4321)".equals(sup.getStatus()), "status reports running(pid=4321)");

            // 3. Touch /tmp/iccoa_stop -> graceful SIGTERM once, no restart
            writeText(stopFlag, "1");
            int cmdsBeforeStop = cmds.size();
            check(!sup.tick(t + 10000L), "iccoa_stop must not launch");
            check("stopped_by_flag".equals(sup.getStatus()), "status == stopped_by_flag");
            check(cmds.size() == cmdsBeforeStop + 1 && ((String) cmds.get(cmds.size() - 1)).indexOf("kill -TERM 4321") >= 0,
                "iccoa_stop sends SIGTERM to running pid");
            // Subsequent tick while stopped must NOT spam kill
            check(!sup.tick(t + 15000L), "still stopped");
            check(cmds.size() == cmdsBeforeStop + 1, "SIGTERM sent only once");

            // 4. Remove /tmp/iccoa_stop & simulate process gone -> crash rate-limited restart
            stopFlag.delete();
            p4321.delete();
            // Trigger 4 more rapid crashes to hit 5/300s rate limit!
            long cur = t + 20000L;
            for (int k = 0; k < 4; k++) {
                boolean launched = sup.tick(cur);
                if (!launched) {
                    // advance past cooldown
                    cur += 65000L;
                    launched = sup.tick(cur);
                }
                check(launched, "crash restart #" + (k + 2) + " launched after cooldown");
                cur += 1000L;
                // Fail to stay up -> records crash & cooldown
                check(!sup.tick(cur), "crash detected -> enters cooldown");
                cur += 65000L;
            }
            check(sup.getTotalLaunches() == 5, "total launches reached 5");
            // 6th launch inside 300s window MUST be rate-limited!
            // Advance slightly past cooldown but still within 300s of launch #1 (t=100000) -> wait:
            // Let's test rate limit explicitly with a fresh supervisor inside a tight 300s window!
            IccoaSupervisor sup2 = new IccoaSupervisor(
                bin, script, disable, stopFlag, pidFile, procDir,
                "/bin/ksh", new File(td, "launch2.log").getPath(),
                0L, 100L, 1000L, mockRunner
            );
            long t2 = 500000L;
            int launched2 = 0;
            // Launch 5 times inside 200 seconds:
            // #1 at t+0 (no cooldown)
            // #2 after crash1 (cooldown 5s) at t+10s
            // #3 after crash2 (cooldown 10s) at t+25s
            // #4 after crash3 (cooldown 20s) at t+50s
            // #5 after crash4 (cooldown 40s) at t+95s
            // #6 after crash5 (cooldown 60s) at t+160s -> STILL inside 300s window of #1 -> RATE LIMITED!
            long[] offsets = new long[] { 0L, 10000L, 25000L, 50000L, 95000L };
            for (int i = 0; i < offsets.length; i++) {
                check(sup2.tick(t2 + offsets[i]), "sup2 launch #" + (i + 1));
                launched2++;
                // mark crashed 1s later
                check(!sup2.tick(t2 + offsets[i] + 1000L), "sup2 crash #" + (i + 1) + " cooldown");
            }
            check(launched2 == 5, "sup2 launched 5 times");
            check(!sup2.tick(t2 + 160000L), "6th launch inside 300s window MUST be blocked");
            check("rate_limited".equals(sup2.getStatus()), "status must be rate_limited, got " + sup2.getStatus());

            // Once oldest timestamp (t2+0) ages out (>300s), launch #6 is permitted again!
            check(sup2.tick(t2 + 301000L), "launch permitted after 300s window slides");
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testSupervisorRootManagedNoDoubleLaunch() throws Exception {
        File td = makeTempDir("sup_root");
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            File bin = new File(td, "touareg_iccoacd");
            File script = new File(td, "start_iccoacd.sh");
            File disable = new File(td, "disable");
            File stopFlag = new File(td, "iccoa_stop");
            File pidFile = new File(td, "iccoa_daemon.pid");
            File rootSupPidFile = new File(td, "iccoa_root_sup.pid");
            File modkitScript = new File(td, "modkit_install.sh");
            File procDir = new File(td, "proc");
            procDir.mkdirs();
            writeText(bin, "#!/bin/sh\n");

            final List cmds = new ArrayList();
            IccoaSupervisor.ProcessRunner mockRunner = new IccoaSupervisor.ProcessRunner() {
                public Process exec(String[] cmd) {
                    cmds.add(cmd[cmd.length - 1]);
                    return new FakeProcess(0);
                }
            };

            IccoaSupervisor sup = new IccoaSupervisor(
                bin, script, disable, stopFlag, pidFile,
                rootSupPidFile, modkitScript, procDir,
                "/bin/ksh", new File(td, "launch.log").getPath(),
                0L, 100L, 1000L, mockRunner
            );

            // Case 1: ModKit Persist install.sh exists, daemon NOT yet up -> root_managed(waiting), ZERO forks!
            writeText(modkitScript, "#!/bin/ksh\n");
            long t = 100000L;
            check(sup.isRootManaged(), "modkitScript exists -> isRootManaged() true");
            check(!sup.tick(t), "root_managed(waiting) MUST NOT fork daemon");
            check("root_managed(waiting)".equals(sup.getStatus()),
                "expected root_managed(waiting), got " + sup.getStatus());
            check(cmds.size() == 0 && sup.getTotalLaunches() == 0, "zero exec calls while root_managed(waiting)");

            // Case 2: Root daemon starts and writes /tmp/iccoa_daemon.pid -> root_managed(pid=7788), ZERO forks!
            writeText(pidFile, "7788\n");
            File p7788 = new File(procDir, "7788");
            p7788.mkdirs();
            check(!sup.tick(t + 5000L), "root_managed(pid=7788) MUST NOT fork daemon");
            check("root_managed(pid=7788)".equals(sup.getStatus()),
                "expected root_managed(pid=7788), got " + sup.getStatus());
            check(cmds.size() == 0, "still zero exec calls");

            // Case 3: Even if /tmp/iccoa_stop is touched while root_managed, Java MUST NOT try to kill root pid!
            writeText(stopFlag, "1");
            check(!sup.tick(t + 10000L), "root_managed ignores stopFlag exec");
            check("root_managed(pid=7788)".equals(sup.getStatus()), "read-only status stays root_managed(pid=7788)");
            check(cmds.size() == 0, "zero kill/fork calls from java user in root_managed mode");
            stopFlag.delete();

            // Case 4: ModKit script removed, BUT /tmp/iccoa_root_sup.pid is alive -> STILL root_managed!
            modkitScript.delete();
            writeText(rootSupPidFile, "6600\n");
            File p6600 = new File(procDir, "6600");
            p6600.mkdirs();
            p7788.delete();
            check(sup.isRootManaged(), "live root_sup pid -> isRootManaged() true");
            check(!sup.tick(t + 15000L), "live root_sup pid MUST NOT fork daemon");
            check("root_managed(waiting)".equals(sup.getStatus()), "waiting when daemon pid dead under live root_sup");
            check(cmds.size() == 0, "still zero exec calls");

            // Case 5: Both ModKit script absent AND root_sup pid dead -> cleanly falls back to Java fork!
            p6600.delete();
            check(!sup.isRootManaged(), "no modkit script and dead root_sup -> fallback mode");
            check(sup.tick(t + 20000L), "fallback mode launches daemon");
            check(sup.getTotalLaunches() == 1 && cmds.size() == 1, "fallback executed 1 launch");
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static final class FakeServiceRef implements ServiceReference {
        final String clazz;
        FakeServiceRef(String clazz) { this.clazz = clazz; }
        public Object getProperty(String key) { return null; }
        public String[] getPropertyKeys() { return new String[0]; }
    }

    private static final class FakeBundleContext implements BundleContext {
        final Hashtable services = new Hashtable();

        void putService(String clazz, Object svc) {
            services.put(clazz, svc);
        }

        public ServiceReference getServiceReference(String clazz) {
            return services.containsKey(clazz) ? new FakeServiceRef(clazz) : null;
        }

        public ServiceReference[] getServiceReferences(String clazz, String filter) {
            if (services.containsKey(clazz)) {
                return new ServiceReference[] { new FakeServiceRef(clazz) };
            }
            return null;
        }

        public Object getService(ServiceReference reference) {
            if (reference instanceof FakeServiceRef) {
                return services.get(((FakeServiceRef) reference).clazz);
            }
            return null;
        }

        public ServiceRegistration registerService(String clazz, Object service, Dictionary properties) {
            return null;
        }
    }

    private static final class FakeAslPropertyManager {
        final Hashtable boolValues = new Hashtable();
        int callCount = 0;
        boolean throwOnCall = false;

        public void valueChangedBoolean(int propId, boolean val) {
            callCount++;
            if (throwOnCall) {
                throw new RuntimeException("simulated ASLPropertyManager failure");
            }
            boolValues.put(new Integer(propId), val ? Boolean.TRUE : Boolean.FALSE);
        }

        Boolean getBool(int propId) {
            return (Boolean) boolValues.get(new Integer(propId));
        }
    }

    private static final class FakeConfigManagerDiag {
        final Hashtable flagValues = new Hashtable();
        final List receivers = new ArrayList();
        final List receiverFlagIds = new ArrayList();
        int setCount = 0;
        int addCount = 0;
        int removeCount = 0;
        boolean throwOnSet = false;
        boolean throwOnAdd = false;

        public void setFeatureFlagValue(String name, boolean val) {
            setCount++;
            if (throwOnSet) {
                throw new RuntimeException("simulated setFeatureFlagValue failure");
            }
            flagValues.put(name, val ? Boolean.TRUE : Boolean.FALSE);
            if (MirrorLinkHider.RT_IS_MIRROR_LINK.equals(name)) {
                // Mirror real ConfigurationManagerImplGenerated synchronous notification to verify zero recursion
                fireFeatureFlag(MirrorLinkHider.FEAT_IS_MIRROR_LINK, val);
            }
        }

        public void addFeatureFlagValueChangeReceiver(FeatureFlagValueChangeReceiver receiver, int flagId) {
            addCount++;
            if (throwOnAdd) {
                throw new RuntimeException("simulated addFeatureFlagValueChangeReceiver failure");
            }
            receivers.add(receiver);
            receiverFlagIds.add(new Integer(flagId));
        }

        public void removeFeatureFlagValueChangeReceiver(FeatureFlagValueChangeReceiver receiver, int flagId) {
            removeCount++;
            for (int i = receivers.size() - 1; i >= 0; i--) {
                if (receivers.get(i) == receiver && ((Integer) receiverFlagIds.get(i)).intValue() == flagId) {
                    receivers.remove(i);
                    receiverFlagIds.remove(i);
                }
            }
        }

        void fireFeatureFlag(int flagId, boolean val) {
            for (int i = 0; i < receivers.size(); i++) {
                if (((Integer) receiverFlagIds.get(i)).intValue() == flagId) {
                    ((FeatureFlagValueChangeReceiver) receivers.get(i)).receiveFeatureFlagValue(flagId, val);
                }
            }
        }
    }

    private static final class FakeDsiProxy {
        final List listenerInterceptors = new ArrayList();
        Class lastTargetClass = null;
        int lastInstanceId = -1;
        int addCount = 0;
        int removeCount = 0;
        boolean throwOnAdd = false;

        public void addListenerInterceptor(Class targetClass, int instanceId, DSIProxyInterceptor interceptor) {
            addCount++;
            if (throwOnAdd) {
                throw new RuntimeException("simulated addListenerInterceptor failure");
            }
            lastTargetClass = targetClass;
            lastInstanceId = instanceId;
            listenerInterceptors.add(interceptor);
        }

        public void removeListenerInterceptor(Class targetClass, int instanceId, DSIProxyInterceptor interceptor) {
            removeCount++;
            listenerInterceptors.remove(interceptor);
        }

        boolean dispatchListenerBefore(int methodId, Object[] callArgs) {
            boolean cont = true;
            for (int i = 0; i < listenerInterceptors.size(); i++) {
                DSIProxyInterceptor it = (DSIProxyInterceptor) listenerInterceptors.get(i);
                if (!it.before(MirrorLinkHider.DSI_SPI_LISTENER_CLS, 0, methodId, callArgs)) {
                    cont = false;
                }
            }
            return cont;
        }
    }

    private static void testMirrorLinkHiderFourPointAndGuards() throws Exception {
        File td = makeTempDir("ml_hide");
        ServiceManager.reset();
        Utils.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());

            FakeAslPropertyManager propMgr = new FakeAslPropertyManager();
            FakeConfigManagerDiag cfgMgr = new FakeConfigManagerDiag();
            FakeDsiProxy dsiProxy = new FakeDsiProxy();

            FakeBundleContext ctx = new FakeBundleContext();
            ctx.putService(MirrorLinkHider.ASL_PROP_MGR_SVC, propMgr);
            ctx.putService(MirrorLinkHider.CFG_MGR_DIAG_SVC, cfgMgr);
            ctx.putService(HmiReflect.DSI_PROXY_SVC, dsiProxy);

            // Seed initial MirrorLink enabled state
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRROR_LINK), Boolean.TRUE);
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRRORLINK_SWAP), Boolean.TRUE);
            cfgMgr.flagValues.put(MirrorLinkHider.RT_IS_MIRROR_LINK, Boolean.TRUE);
            SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG = true;
            SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP = true;

            MirrorLinkHider hider = new MirrorLinkHider(ctx, td.getPath());
            check("pending".equals(hider.getStatusSummary()), "status pending before install");

            hider.install(IccoaBridgeTest.class.getClassLoader());

            // 1. Verify ASL 1610052 (-> Model 10770) & ASL 2910057 (-> Model 70458) set to false
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "ASL 1610052 (MIRROR_LINK) must be set false");
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRRORLINK_SWAP)),
                "ASL 2910057 (MIRRORLINK_SWAP) must be set false");

            // 2. Verify FeatureFlag 182 string set to false
            check(Boolean.FALSE.equals(cfgMgr.flagValues.get(MirrorLinkHider.RT_IS_MIRROR_LINK)),
                "ASL.Configuration.isMirrorLink must be set false");

            // 3. Verify SmartPhoneIntegrationGlobalProperyAccessor.setMirrorlinkDIAG/SWaP(false)
            check(!SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG,
                "setMirrorlinkDIAG(false) must be invoked");
            check(!SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "setMirrorlinkSWaP(false) must be invoked");
            check(SmartPhoneIntegrationGlobalProperyAccessor.setMirrorlinkDiagCalls == 1,
                "setMirrorlinkDIAG called once on init");
            check(SmartPhoneIntegrationGlobalProperyAccessor.setMirrorlinkSwapCalls == 1,
                "setMirrorlinkSWaP called once on init");

            // 4. Verify shields registered
            check(hider.isFfGuardInstalled() && cfgMgr.addCount == 1 && cfgMgr.receivers.size() == 1,
                "FeatureFlagValueChangeReceiver(182) registered");
            check(((Integer) cfgMgr.receiverFlagIds.get(0)).intValue() == MirrorLinkHider.FEAT_IS_MIRROR_LINK,
                "FeatureFlag guard bound to ID 182");
            check(hider.isSwapMaskInstalled() && dsiProxy.addCount == 1
                && dsiProxy.lastTargetClass == DSISmartphoneIntegrationListener.class
                && dsiProxy.lastInstanceId == 0,
                "DSISmartphoneIntegrationListener interceptor registered on instance 0");
            check("ok(p=1,f=1,s=1,a=1,g=1,m=1,rb=0,mk=0)".equals(hider.getStatusSummary()),
                "compact status summary matches expected ok(...), got " + hider.getStatusSummary());

            // 5. Verify FeatureFlag 182 rebound callback re-suppresses all 4 points
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRROR_LINK), Boolean.TRUE);
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRRORLINK_SWAP), Boolean.TRUE);
            cfgMgr.flagValues.put(MirrorLinkHider.RT_IS_MIRROR_LINK, Boolean.TRUE);
            SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG = true;
            SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP = true;

            cfgMgr.fireFeatureFlag(MirrorLinkHider.FEAT_IS_MIRROR_LINK, true);
            check(hider.getReboundCount() == 1, "reboundCount == 1 after FF 182=true");
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "FF 182 rebound re-suppressed ASL 1610052");
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRRORLINK_SWAP)),
                "FF 182 rebound re-suppressed ASL 2910057");
            check(Boolean.FALSE.equals(cfgMgr.flagValues.get(MirrorLinkHider.RT_IS_MIRROR_LINK)),
                "FF 182 rebound re-suppressed ASL.Configuration.isMirrorLink");
            check(!SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG
                && !SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "FF 182 rebound re-suppressed SPIAccessor DIAG & SWaP");

            // FF 182=false and unrelated flagId must NOT trigger rebound
            int applyBeforeNoop = hider.getApplyCount();
            cfgMgr.fireFeatureFlag(MirrorLinkHider.FEAT_IS_MIRROR_LINK, false);
            cfgMgr.fireFeatureFlag(99, true);
            check(hider.getReboundCount() == 1 && hider.getApplyCount() == applyBeforeNoop,
                "FF 182=false or unrelated flagId must not trigger rebound");

            // Followup poll after 250ms re-suppresses late AdaptationSetter overwrite
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRROR_LINK), Boolean.TRUE);
            hider.poll(System.currentTimeMillis() + MirrorLinkHider.REBOUND_FOLLOWUP_MS + 100L);
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "post-rebound followup poll re-suppressed late ASL 1610052 overwrite");

            // 6. Verify updateSWaPStatus bit 0 mask preserves CarPlay(bit1), GAL(bit2), CarLife(bit3)
            check(MirrorLinkHider.maskSwapStatus(0x0F) == 0x0E, "0x0F -> 0x0E");
            check(MirrorLinkHider.maskSwapStatus(0x0B) == 0x0A, "0x0B -> 0x0A");
            check(MirrorLinkHider.maskSwapStatus(0x01) == 0x00, "0x01 -> 0x00");
            check(MirrorLinkHider.maskSwapStatus(0x0E) == 0x0E, "0x0E unchanged");
            check(MirrorLinkHider.maskSwapStatus(0x1F) == 0x1E, "high bits preserved");

            // Full SWaP bitmask: ML(1) | CarPlay(2) | GAL(4) | CarLife(8) = 0x0F -> 0x0E
            Object[] swapArgs1 = new Object[] { new Integer(0x0F), new Integer(1) };
            boolean pass1 = dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_SWAP_STATUS, swapArgs1);
            check(pass1, "updateSWaPStatus interceptor must return true (pass through)");
            check(((Integer) swapArgs1[0]).intValue() == 0x0E,
                "bit 0 (ML) cleared while CarPlay(bit1)+GAL(bit2)+CarLife(bit3) preserved (0x0E)");
            check(((Integer) swapArgs1[1]).intValue() == 1, "validFlag arg preserved");
            check(hider.getSwapMaskCount() == 1, "swapMaskCount == 1");

            // ML(1) | CarPlay(2) | CarLife(8) = 0x0B -> 0x0A (CarPlay + CarLife preserved)
            Object[] swapArgs2 = new Object[] { new Integer(0x0B), new Integer(1) };
            boolean pass2 = dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_SWAP_STATUS, swapArgs2);
            check(pass2 && ((Integer) swapArgs2[0]).intValue() == 0x0A,
                "0x0B -> 0x0A preserves CarPlay(2) + CarLife(8)");
            check(hider.getSwapMaskCount() == 2, "swapMaskCount == 2");

            // Already clear bit 0 (0x0A) -> untouched, no extra mask count
            Object[] swapArgs3 = new Object[] { new Integer(0x0A), new Integer(1) };
            dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_SWAP_STATUS, swapArgs3);
            check(((Integer) swapArgs3[0]).intValue() == 0x0A && hider.getSwapMaskCount() == 2,
                "0x0A with bit 0 already clear must remain unchanged");

            // Non-SWaP listener call (e.g. updateDeviceConnectionState) -> untouched
            Object[] otherArgs = new Object[] { new Integer(0x0F), new Integer(2) };
            boolean passOther = dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_CONN_STATE, otherArgs);
            check(passOther && ((Integer) otherArgs[0]).intValue() == 0x0F,
                "unrelated SPI listener method must not be modified");

            // 7. Verify clean stop() unregisters both shields
            hider.stop();
            check(dsiProxy.removeCount == 1 && dsiProxy.listenerInterceptors.size() == 0,
                "stop() unregistered DSI swap mask interceptor");
            check(cfgMgr.removeCount == 1 && cfgMgr.receivers.size() == 0,
                "stop() unregistered FeatureFlag 182 receiver");
            check("stopped".equals(hider.getStatusSummary()), "status == stopped after stop()");
        } finally {
            ServiceManager.reset();
            Utils.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testMirrorLinkHiderServiceManagerFallbackAndNativeHostCoop() throws Throwable {
        File td = makeTempDir("ml_coop");
        ServiceManager.reset();
        Utils.reset();
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());

            // 1. ServiceManager static field fallback (no OSGi BundleContext services!)
            FakeAslPropertyManager propMgr = new FakeAslPropertyManager();
            FakeConfigManagerDiag cfgMgr = new FakeConfigManagerDiag();
            ServiceManager.aslPropertyManager = propMgr;
            ServiceManager.configManagerDiag = cfgMgr;

            HmiViewProbe hmiProbe = new HmiViewProbe(null, td.getPath(), 0L);
            MirrorLinkHider hider = hmiProbe.getMirrorLinkHider();
            hider.install(IccoaBridgeTest.class.getClassLoader());

            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "ServiceManager fallback sets ASL 1610052=false");
            check(Boolean.FALSE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRRORLINK_SWAP)),
                "ServiceManager fallback sets ASL 2910057=false");
            check(Boolean.FALSE.equals(cfgMgr.flagValues.get(MirrorLinkHider.RT_IS_MIRROR_LINK)),
                "ServiceManager fallback sets isMirrorLink=false");
            check(!SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG
                && !SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "ServiceManager fallback sets SPIAccessor DIAG/SWaP=false");
            check(hider.isFfGuardInstalled(), "ServiceManager fallback installs FF 182 guard");

            // 2. Verify CarlifeNativeHost.SpiListenerInterceptor collaborates on updateSWaPStatus
            //    without breaking real CarPlay updateDeviceConnectionState handling
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            CarlifeNativeHost host = new CarlifeNativeHost(null, hmiProbe, udp, td.getPath());

            Field fSpiType = CarlifeNativeHost.class.getDeclaredField("spiTypeIdx");
            fSpiType.setAccessible(true);
            fSpiType.set(host, new Integer(Utils.SPI_TYPE_IDX));
            Field fMidConn = CarlifeNativeHost.class.getDeclaredField("spiMidUpdateConnState");
            fMidConn.setAccessible(true);
            fMidConn.set(host, new Integer(Utils.MID_UPDATE_CONN_STATE));
            Field fMidSwap = CarlifeNativeHost.class.getDeclaredField("spiMidUpdateSwap");
            fMidSwap.setAccessible(true);
            fMidSwap.set(host, new Integer(Utils.MID_UPDATE_SWAP_STATUS));

            Class spiLsnInner = Class.forName("vwiccoa.CarlifeNativeHost$SpiListenerInterceptor");
            Constructor ctor = spiLsnInner.getDeclaredConstructor(new Class[] { CarlifeNativeHost.class });
            ctor.setAccessible(true);
            InvocationHandler spiHandler = (InvocationHandler) ctor.newInstance(new Object[] { host });
            Method mBefore = DSIProxyInterceptor.class.getMethod("before",
                new Class[] { String.class, Integer.TYPE, Integer.TYPE, Object[].class });

            // 2a. updateSWaPStatus(0x0F, 1) via CarlifeNativeHost.SpiListenerInterceptor -> 0x0E & pass-through
            Object[] swapArgs = new Object[] { new Integer(0x0F), new Integer(1) };
            Object retSwap = spiHandler.invoke(null, mBefore, new Object[] {
                MirrorLinkHider.DSI_SPI_LISTENER_CLS, new Integer(0),
                new Integer(Utils.MID_UPDATE_SWAP_STATUS), swapArgs
            });
            check(Boolean.TRUE.equals(retSwap), "CarlifeNativeHost SpiListenerInterceptor returns TRUE on updateSWaPStatus");
            check(((Integer) swapArgs[0]).intValue() == 0x0E,
                "CarlifeNativeHost SpiListenerInterceptor clears bit 0 and keeps CarPlay/GAL/CarLife (0x0E)");
            check(hider.getSwapMaskCount() == 1, "shared MirrorLinkHider counted mask once");

            // 2b. Idempotent second pass through MirrorLinkHider does not double-count or touch other bits
            boolean secondMasked = hider.maskSwapStatusArgs(swapArgs, "hider_dsi");
            check(!secondMasked && ((Integer) swapArgs[0]).intValue() == 0x0E && hider.getSwapMaskCount() == 1,
                "second mask pass is strictly idempotent");

            // 2c-0. v1.9.3 HiCar coexistence: virtual HiCar device 9003 MUST NOT falsely trigger real CarPlay busy!
            Object[] hicarConnArgs = new Object[] {
                new Integer(CarlifeNativeHost.HICAR_VIRTUAL_DEVICE_ID),
                new Integer(CarlifeNativeHost.DEVICECONNECTIONSTATE_CONNECTED),
                new Integer(32), new Integer(1)
            };
            Object retHicarConn = spiHandler.invoke(null, mBefore, new Object[] {
                MirrorLinkHider.DSI_SPI_LISTENER_CLS, new Integer(0),
                new Integer(Utils.MID_UPDATE_CONN_STATE), hicarConnArgs
            });
            check(Boolean.TRUE.equals(retHicarConn), "HiCar 9003 updateDeviceConnectionState returns TRUE");
            check(!host.isRealDeviceBusy(), "HiCar virtual device 9003 MUST NOT set realDeviceBusy=true");

            // 2c. Real CarPlay updateDeviceConnectionState still works 100% identically
            Object[] cpConnArgs = new Object[] {
                new Integer(1), new Integer(CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED),
                new Integer(2), new Integer(1)
            };
            Object retConn = spiHandler.invoke(null, mBefore, new Object[] {
                MirrorLinkHider.DSI_SPI_LISTENER_CLS, new Integer(0),
                new Integer(Utils.MID_UPDATE_CONN_STATE), cpConnArgs
            });
            check(Boolean.TRUE.equals(retConn), "updateDeviceConnectionState still returns TRUE");
            check(host.isRealDeviceBusy() && host.getRealBusyDevId() == 1
                && "spi_listener".equals(host.getRealBusySource()),
                "CarlifeNativeHost real CarPlay detection via SpiListenerInterceptor preserved zero-regression");

            // 3. Full TouchProbeManager state snapshot includes version=1.9.3 + mirrorlink_hide and stays < 1600 B
            TouchZoneFilter filter = new TouchZoneFilter(td.getPath());
            SteeringKeyBridge keyBridge = new SteeringKeyBridge(null, hmiProbe, host, filter, udp, 0L);
            IccoaSupervisor sup = new IccoaSupervisor();
            TouchProbeManager mgr = new TouchProbeManager(
                null, filter, udp, hmiProbe, host, keyBridge, sup, td.getPath(), 0L, 200L
            );
            mgr.pollRuntimeSwitches(System.currentTimeMillis());

            String fullSnap = readText(stateFile);
            int fullLen = fullSnap.getBytes("UTF-8").length;
            check(fullSnap.indexOf("version=1.9.3\n") >= 0, "full snapshot reports version=1.9.3");
            check(fullSnap.indexOf("mirrorlink_hide=ok(p=1,f=1,s=1,a=1,g=1,m=0,rb=0,mk=1)\n") >= 0,
                "full snapshot exports compact mirrorlink_hide summary, got:\n" + fullSnap);
            check(fullLen < 1600, "full state snapshot MUST remain < 1600 B (got " + fullLen + " B)");

            hmiProbe.stop();
            udp.close();
        } finally {
            ServiceManager.reset();
            Utils.reset();
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testMirrorLinkHiderBypassValveAndExceptionResilience() throws Exception {
        File td = makeTempDir("ml_bypass_err");
        ServiceManager.reset();
        Utils.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());

            FakeAslPropertyManager propMgr = new FakeAslPropertyManager();
            FakeConfigManagerDiag cfgMgr = new FakeConfigManagerDiag();
            FakeDsiProxy dsiProxy = new FakeDsiProxy();
            FakeBundleContext ctx = new FakeBundleContext();
            ctx.putService(MirrorLinkHider.ASL_PROP_MGR_SVC, propMgr);
            ctx.putService(MirrorLinkHider.CFG_MGR_DIAG_SVC, cfgMgr);
            ctx.putService(HmiReflect.DSI_PROXY_SVC, dsiProxy);

            // Case A: /tmp/iccoa_show_mirrorlink exists BEFORE install -> full bypass
            File bypassFile = new File(td, "iccoa_show_mirrorlink");
            writeText(bypassFile, "1");
            MirrorLinkHider hBypass = new MirrorLinkHider(ctx, td.getPath());
            hBypass.install(IccoaBridgeTest.class.getClassLoader());
            check(hBypass.isBypassed(), "isBypassed() true when iccoa_show_mirrorlink exists");
            check("bypassed".equals(hBypass.getStatusSummary()), "status == bypassed");
            check(propMgr.callCount == 0 && cfgMgr.setCount == 0 && cfgMgr.addCount == 0 && dsiProxy.addCount == 0,
                "bypass valve skips all ASL/FF/DSI mutations");
            check(SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG
                && SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "bypass valve leaves SPIAccessor MirrorLink flags untouched");

            // Case A2 (v1.9.3 HiCar icon coexistence): /mnt/app/eso/bin/apps/touareg_hicar/icon_on_mirrorlink
            // exists BEFORE install -> full bypass so CarPlay + ICCOA + HiCar 3 icons display together!
            bypassFile.delete();
            File hicarIconFlag = new File(td, "icon_on_mirrorlink");
            writeText(hicarIconFlag, "1");
            MirrorLinkHider hHicarIcon = new MirrorLinkHider(ctx, td.getPath(), hicarIconFlag.getPath());
            hHicarIcon.install(IccoaBridgeTest.class.getClassLoader());
            check(hHicarIcon.isBypassed(), "isBypassed() true when icon_on_mirrorlink exists");
            check(hicarIconFlag.getPath().equals(hHicarIcon.getBypassPath()),
                "getBypassPath() returns icon_on_mirrorlink path");
            check("bypassed".equals(hHicarIcon.getStatusSummary()), "status == bypassed for icon_on_mirrorlink");
            check(propMgr.callCount == 0 && cfgMgr.setCount == 0 && cfgMgr.addCount == 0 && dsiProxy.addCount == 0,
                "icon_on_mirrorlink bypass skips all ASL/FF/DSI mutations");
            check(SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkDIAG
                && SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "icon_on_mirrorlink bypass leaves SPIAccessor MirrorLink flags untouched");
            Object[] iconSwapArgs = new Object[] { new Integer(0x0F), new Integer(1) };
            check(!hHicarIcon.maskSwapStatusArgs(iconSwapArgs, "spi_listener")
                && ((Integer) iconSwapArgs[0]).intValue() == 0x0F,
                "icon_on_mirrorlink bypass leaves updateSWaPStatus bit 0 unmasked");
            hicarIconFlag.delete();

            // Case A3 (v1.9.3): /tmp/hicar_show_mirrorlink exists BEFORE install -> full bypass
            File hicarTmpFlag = new File(td, MirrorLinkHider.HICAR_TMP_SHOW_FLAG_NAME);
            writeText(hicarTmpFlag, "1");
            MirrorLinkHider hHicarTmp = new MirrorLinkHider(ctx, td.getPath(), hicarIconFlag.getPath());
            hHicarTmp.install(IccoaBridgeTest.class.getClassLoader());
            check(hHicarTmp.isBypassed(), "isBypassed() true when hicar_show_mirrorlink exists");
            check("bypassed".equals(hHicarTmp.getStatusSummary()), "status == bypassed for hicar_show_mirrorlink");
            check(propMgr.callCount == 0 && cfgMgr.setCount == 0 && cfgMgr.addCount == 0 && dsiProxy.addCount == 0,
                "hicar_show_mirrorlink bypass skips all ASL/FF/DSI mutations");
            hicarTmpFlag.delete();

            // Case B: Runtime creation of /tmp/iccoa_show_mirrorlink skips rebound & SWaP masking
            MirrorLinkHider hRuntime = new MirrorLinkHider(ctx, td.getPath(), hicarIconFlag.getPath());
            hRuntime.install(IccoaBridgeTest.class.getClassLoader());
            check(hRuntime.isFfGuardInstalled() && hRuntime.isSwapMaskInstalled(), "installed cleanly without bypass");

            writeText(bypassFile, "1");
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRROR_LINK), Boolean.TRUE);
            cfgMgr.fireFeatureFlag(MirrorLinkHider.FEAT_IS_MIRROR_LINK, true);
            check(Boolean.TRUE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "runtime bypass valve skips FF 182 rebound suppression");
            check(hRuntime.getReboundCount() == 0, "reboundCount remains 0 while bypassed");

            Object[] swapArgs = new Object[] { new Integer(0x0F), new Integer(1) };
            dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_SWAP_STATUS, swapArgs);
            check(((Integer) swapArgs[0]).intValue() == 0x0F && hRuntime.getSwapMaskCount() == 0,
                "runtime bypass valve leaves updateSWaPStatus bit 0 unmasked");

            hRuntime.poll(System.currentTimeMillis() + 3000L);
            check("bypassed".equals(hRuntime.getStatusSummary()), "runtime bypass reflected in status summary");
            bypassFile.delete();

            // Case B2 (v1.9.3): Runtime creation of icon_on_mirrorlink also skips rebound & SWaP masking
            writeText(hicarIconFlag, "1");
            propMgr.boolValues.put(new Integer(MirrorLinkHider.ASL_PROP_MIRROR_LINK), Boolean.TRUE);
            cfgMgr.fireFeatureFlag(MirrorLinkHider.FEAT_IS_MIRROR_LINK, true);
            check(Boolean.TRUE.equals(propMgr.getBool(MirrorLinkHider.ASL_PROP_MIRROR_LINK)),
                "runtime icon_on_mirrorlink skips FF 182 rebound suppression");
            Object[] swapArgs2 = new Object[] { new Integer(0x0F), new Integer(1) };
            dsiProxy.dispatchListenerBefore(Utils.MID_UPDATE_SWAP_STATUS, swapArgs2);
            check(((Integer) swapArgs2[0]).intValue() == 0x0F && hRuntime.getSwapMaskCount() == 0,
                "runtime icon_on_mirrorlink leaves updateSWaPStatus bit 0 unmasked");
            hRuntime.poll(System.currentTimeMillis() + 6000L);
            check("bypassed".equals(hRuntime.getStatusSummary()), "runtime icon_on_mirrorlink reflected in status summary");
            hRuntime.stop();
            hicarIconFlag.delete();

            // Case C: Reflection exceptions on ASL/FF/DSI/DIAG must NEVER crash and must isolate working points + throttle logs
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            propMgr.throwOnCall = true;
            cfgMgr.throwOnSet = true;
            cfgMgr.throwOnAdd = true;
            dsiProxy.throwOnAdd = true;
            SmartPhoneIntegrationGlobalProperyAccessor.throwOnSetMirrorlinkDiag = true;
            SmartPhoneIntegrationGlobalProperyAccessor.throwOnSetMirrorlinkSwap = false;

            MirrorLinkHider hBroken = new MirrorLinkHider(ctx, td.getPath());
            hBroken.install(IccoaBridgeTest.class.getClassLoader());
            check(!SmartPhoneIntegrationGlobalProperyAccessor.mirrorlinkSWaP,
                "isolated fault handling: setMirrorlinkSWaP(false) still succeeded despite other failures");
            check(hBroken.getErrCount() >= 5, "errors tracked without throwing");
            check(hBroken.getStatusSummary().indexOf("partial(") == 0,
                "partial status reported when 1 point succeeds, got " + hBroken.getStatusSummary());

            // Repeated failures must throttle logs (zero log spam)
            SmartPhoneIntegrationGlobalProperyAccessor.throwOnSetMirrorlinkSwap = true;
            int logLinesBeforeStorm = countLines(readText(logFile));
            for (int i = 0; i < 20; i++) {
                hBroken.applyHideNow(IccoaBridgeTest.class.getClassLoader(), "storm#" + i);
            }
            int addedLogLines = countLines(readText(logFile)) - logLinesBeforeStorm;
            check(hBroken.getErrCount() >= 80, "all 20 storm cycles recorded errors safely");
            check(addedLogLines <= 12, "error & apply log throttling prevents spam (added " + addedLogLines + " lines)");
            check(hBroken.getStatusSummary().indexOf("degraded(") == 0,
                "degraded status reported when all points fail, got " + hBroken.getStatusSummary());
            hBroken.stop();

            // Case D: Completely empty environment (null ctx, null ServiceManager) -> zero crash
            ServiceManager.reset();
            MirrorLinkHider hEmpty = new MirrorLinkHider(null, td.getPath());
            hEmpty.install(IccoaBridgeTest.class.getClassLoader());
            hEmpty.poll(System.currentTimeMillis() + 5000L);
            hEmpty.stop();
            check("stopped".equals(hEmpty.getStatusSummary()), "empty environment lifecycle clean");
        } finally {
            ServiceManager.reset();
            Utils.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static final class FakeDsiCarplaySvc {
        boolean active = false;
        public boolean isCarPlayActive() { return active; }
    }

    public static final class FakeDeviceInfo {
        public String os;
        public String brand;
        public String model;
    }

    private static final class FakeDeviceInfoNotifListener {
        Object lastInfo = null;
        public void updateDeviceInfo(Object info, int valid) {
            lastInfo = info;
        }
    }

    private static void testV17DsiCarplayProbeAndIccoaBrand() throws Throwable {
        File td = makeTempDir("v17_dsi_brand");
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            File logFile = new File(td, "bridge.log");
            File stateFile = new File(td, "bridge.state");
            ProbeLog.setPathsForTest(logFile.getPath(), stateFile.getPath());
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());

            // 1. Environment without org.dsi.ifc.carplay.DSICarplay -> zero exception, inactive
            ASLCarPlayFactory.carPlayActive = false;
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_DISCONNECTED;
            CarlifeNativeHost hostNoDsi = new CarlifeNativeHost(null, null, udp, td.getPath());
            hostNoDsi.poll(1000L, false);
            check(!hostNoDsi.isRealDeviceBusy() && "none".equals(hostNoDsi.getRealBusySource()),
                "missing DSICarplay class must cleanly report inactive without throwing");

            // 2. OSGi DSICarplay service reports active wireless CarPlay even when ASL & SPIAccessor are idle!
            FakeBundleContext ctx = new FakeBundleContext();
            FakeDsiCarplaySvc dsiCp = new FakeDsiCarplaySvc();
            dsiCp.active = true;
            ctx.putService(CarlifeNativeHost.DSI_CARPLAY_CLS, dsiCp);

            CarlifeNativeHost hostDsi = new CarlifeNativeHost(ctx, null, udp, td.getPath());
            hostDsi.poll(1000L, false);
            check(hostDsi.isRealDeviceBusy(), "DSICarplay read-only probe detects active wireless CarPlay");
            check("dsi_carplay".equals(hostDsi.getRealBusySource()), "realBusySource == dsi_carplay");

            dsiCp.active = false;
            hostDsi.poll(3000L, false);
            check(!hostDsi.isRealDeviceBusy() && "none".equals(hostDsi.getRealBusySource()),
                "DSICarplay read-only probe clears cleanly when session ends");

            // 3. Virtual device info brand is now "ICCOA" (not "Samsung")
            FakeDeviceInfoNotifListener notif = new FakeDeviceInfoNotifListener();
            Field fNotif = CarlifeNativeHost.class.getDeclaredField("carlifeNotifListener");
            fNotif.setAccessible(true);
            fNotif.set(hostDsi, notif);
            Field fClsInfo = CarlifeNativeHost.class.getDeclaredField("clsDeviceInfo");
            fClsInfo.setAccessible(true);
            fClsInfo.set(hostDsi, FakeDeviceInfo.class);
            Method mSendInfo = CarlifeNativeHost.class.getDeclaredMethod("sendCarlifeUpdateDeviceInfo", new Class[0]);
            mSendInfo.setAccessible(true);
            mSendInfo.invoke(hostDsi, new Object[0]);

            check(notif.lastInfo instanceof FakeDeviceInfo, "updateDeviceInfo invoked");
            FakeDeviceInfo info = (FakeDeviceInfo) notif.lastInfo;
            check("Android".equals(info.os), "virtual DeviceInfo os == Android");
            check("ICCOA".equals(info.brand), "v1.7 virtual DeviceInfo brand MUST be ICCOA (not Samsung)");
            check(CarlifeNativeHost.VIRTUAL_DEVICE_NAME.equals(info.model), "virtual DeviceInfo model == ICCOA CarLink");

            udp.close();
        } finally {
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static final class FakeAudioManagement implements DSIAudioManagement {
        final List calls = new ArrayList();
        DSIAudioManagementListener listener = null;
        int setNotifCount = 0;
        int clearNotifCount = 0;
        int initialEntConn = 21;
        int curEntConn = 21;
        boolean failNext167 = false;
        boolean pauseNext168 = false;
        boolean startOnlyNoFade168 = false;
        boolean hfpBlocked104 = false;
        boolean stuckAnn112 = false;
        boolean annReleaseDropsToIdle = false;
        int activeConnOverride = -1;

        public void setNotification(int[] attrs, DSIListener l) {
            setNotifCount++;
            if (l instanceof DSIAudioManagementListener) {
                listener = (DSIAudioManagementListener) l;
            }
            calls.add("setNotification:" + (attrs != null ? attrs.length : 0));
        }

        public void clearNotification(int[] attrs, DSIListener l) {
            clearNotifCount++;
            calls.add("clearNotification");
        }

        public void getActiveConnection(int amp) {
            calls.add("getActiveConnection:" + amp);
            if (listener != null) {
                int act = (activeConnOverride >= 0) ? activeConnOverride : initialEntConn;
                listener.updateActiveConnection(act, 0, 1);
            }
        }

        public void getActiveEntertainmentConnection(int amp) {
            calls.add("getActiveEntertainmentConnection:" + amp);
            if (listener != null) {
                listener.updateActiveEntertainmentConnection(initialEntConn, 1, 1);
                listener.updateAMAvailable(3, 1);
            }
        }

        public void requestConnection(int conn, int amp, int chan) {
            calls.add("req:" + conn + "," + amp + "," + chan);
            if (listener == null) return;
            if (failNext167 && conn == 167) {
                failNext167 = false;
                listener.errorConnection(conn, amp, 5);
                return;
            }
            if (pauseNext168 && conn == 168) {
                pauseNext168 = false;
                listener.updateActiveConnection(104, amp, 1);
                listener.pauseConnection(conn, amp);
                return;
            }
            if (hfpBlocked104 && conn == 168) {
                listener.updateActiveConnection(104, amp, 1);
                listener.pauseConnection(conn, amp);
                return;
            }
            if (startOnlyNoFade168 && conn == 168) {
                listener.updateActiveConnection(104, amp, 1);
                listener.startConnection(conn, amp);
                return;
            }
            listener.startConnection(conn, amp);
        }

        public void fadeToConnection(int conn, int amp) {
            calls.add("fade:" + conn + "," + amp);
            if (listener == null) return;
            if (startOnlyNoFade168 && conn == 168) {
                startOnlyNoFade168 = false;
                // Simulate timeout: no fadedIn(168), activeConn remains 104!
                return;
            }
            listener.fadedIn(conn, amp);
            listener.updateActiveConnection(conn, amp, 1);
            if (conn != 168 && conn != 170) {
                curEntConn = conn;
                listener.updateActiveEntertainmentConnection(conn, amp, 1);
            }
        }

        public void releaseConnection(int conn, int amp) {
            calls.add("rel:" + conn + "," + amp);
            if (listener == null) return;
            if (conn == 104 || conn == 106 || conn == 174 || conn == 103) {
                if (hfpBlocked104 && conn == 104) {
                    hfpBlocked104 = false;
                    activeConnOverride = -1;
                    listener.stopConnection(conn, amp);
                    listener.updateActiveConnection(curEntConn, 0, 1);
                }
                return;
            }
            if (conn == 112 || conn == 117 || conn == 120 || conn == 122 || conn == 154 || conn == 160) {
                if (conn == 112) {
                    stuckAnn112 = false;
                    activeConnOverride = -1;
                }
                listener.stopConnection(conn, amp);
                listener.updateActiveConnection(annReleaseDropsToIdle ? 122 : curEntConn, 0, 1);
                return;
            }
            listener.stopConnection(conn, amp);
            if (conn == 168 || conn == 170) {
                listener.updateActiveConnection(curEntConn, 0, 1);
            } else {
                curEntConn = 0;
                listener.updateActiveConnection(0, 0, 1);
                listener.updateActiveEntertainmentConnection(0, 0, 1);
            }
        }
    }

    private static final class FakeBluetooth implements DSIBluetooth {
        final List calls = new ArrayList();
        final FakeAudioManagement linkedAm;
        DSIBluetoothListener listener = null;
        TrustedDevice[] initialDevices = null;
        int setNotifCount = 0;
        int clearNotifCount = 0;
        int[] lastSubscribedAttrs = null;
        boolean deliverOnFirstSub = true;
        boolean disconnectClearsHfp = true;

        FakeBluetooth(FakeAudioManagement linkedAm) {
            this.linkedAm = linkedAm;
        }

        public void setNotification(int[] attrs, DSIListener l) {
            setNotifCount++;
            lastSubscribedAttrs = attrs;
            calls.add("btSetNotif:" + (attrs != null ? attrs.length : 0));
            if (l instanceof DSIBluetoothListener) {
                listener = (DSIBluetoothListener) l;
                if (initialDevices != null && (deliverOnFirstSub || setNotifCount >= 2)) {
                    listener.updateTrustedDevices(initialDevices, 1);
                }
            }
        }

        public void clearNotification(int[] attrs, DSIListener l) {
            clearNotifCount++;
            calls.add("btClearNotif");
        }

        public void requestDisconnectService(String deviceAddress, int serviceType) {
            calls.add("btDisc:" + deviceAddress + ":" + serviceType);
            if (disconnectClearsHfp && linkedAm != null) {
                linkedAm.hfpBlocked104 = false;
                linkedAm.activeConnOverride = -1;
                if (linkedAm.listener != null) {
                    linkedAm.listener.updateActiveConnection(linkedAm.curEntConn, 0, 1);
                }
            }
        }

        public void requestConnectService(String deviceAddress, int serviceType, String pin) {
            calls.add("btConn:" + deviceAddress + ":" + serviceType);
        }

        public void requestReconnectSuspend(boolean suspend) {
            calls.add("btSuspend:" + suspend);
        }
    }

    private static final class FakePhoneManager implements DSIPhoneManager {
        final List calls = new ArrayList();
        final FakeAudioManagement linkedAm;
        DSIPhoneManagerListener listener = null;
        Device[] initialDevices = null;
        int[] lastSubscribedAttrs = null;
        int setNotifCount = 0;
        int clearNotifCount = 0;
        boolean deliverOnFirstSub = true;
        boolean disconnectClearsHfp = true;

        FakePhoneManager(FakeAudioManagement linkedAm) {
            this.linkedAm = linkedAm;
        }

        public void setNotification(int[] attrs, DSIListener l) {
            setNotifCount++;
            lastSubscribedAttrs = attrs;
            calls.add("pmSetNotif:" + (attrs != null ? attrs.length : 0));
            if (l instanceof DSIPhoneManagerListener) {
                listener = (DSIPhoneManagerListener) l;
                if (initialDevices != null && (deliverOnFirstSub || setNotifCount >= 2)) {
                    listener.updateKnownDevices(initialDevices, 1);
                }
            }
        }

        public void clearNotification(int[] attrs, DSIListener l) {
            clearNotifCount++;
            calls.add("pmClearNotif");
        }

        public void requestDisconnectService(String deviceId, int serviceType) {
            calls.add("pmDisc:" + deviceId + ":" + serviceType);
            if (disconnectClearsHfp && linkedAm != null) {
                linkedAm.hfpBlocked104 = false;
                linkedAm.activeConnOverride = -1;
                if (linkedAm.listener != null) {
                    linkedAm.listener.updateActiveConnection(linkedAm.curEntConn, 0, 1);
                }
            }
        }

        public void requestConnectService(String deviceId, int serviceType, String pin) {
            calls.add("pmConn:" + deviceId + ":" + serviceType);
        }

        public void requestReconnectSuspend(boolean suspend) {
            calls.add("pmSuspend:" + suspend);
        }
    }

    private static final class FakeAudioDsiProxy {
        final FakeAudioManagement svc;
        final FakeBluetooth btSvc;
        final FakePhoneManager pmSvc;
        int getServiceCount = 0;
        int addRespLsnCount = 0;
        int remRespLsnCount = 0;

        FakeAudioDsiProxy(FakeAudioManagement svc) {
            this(svc, null, null);
        }

        FakeAudioDsiProxy(FakeAudioManagement svc, FakeBluetooth btSvc) {
            this(svc, btSvc, null);
        }

        FakeAudioDsiProxy(FakeAudioManagement svc, FakeBluetooth btSvc, FakePhoneManager pmSvc) {
            this.svc = svc;
            this.btSvc = btSvc;
            this.pmSvc = pmSvc;
        }

        public Object getService(Object target, Class svcCls) {
            getServiceCount++;
            if (DSIAudioManagement.class.equals(svcCls)) return svc;
            if (DSIBluetooth.class.equals(svcCls)) return btSvc;
            if (DSIPhoneManager.class.equals(svcCls)) return pmSvc;
            return null;
        }

        public void addResponseListener(Object target, Class lsnCls, DSIListener l) {
            addRespLsnCount++;
            if (l instanceof DSIAudioManagementListener) {
                svc.listener = (DSIAudioManagementListener) l;
            }
            if (l instanceof DSIBluetoothListener && btSvc != null) {
                btSvc.listener = (DSIBluetoothListener) l;
            }
            if (l instanceof DSIPhoneManagerListener && pmSvc != null) {
                pmSvc.listener = (DSIPhoneManagerListener) l;
            }
        }

        public void removeResponseListener(Object target, Class lsnCls, DSIListener l) {
            remRespLsnCount++;
        }
    }

    private static String httpGetLocal(int port, String path) throws Exception {
        Socket s = new Socket("127.0.0.1", port);
        s.setSoTimeout(3000);
        try {
            OutputStream out = s.getOutputStream();
            String req = "GET " + path + " HTTP/1.0\r\nHost: 127.0.0.1:" + port + "\r\nConnection: close\r\n\r\n";
            out.write(req.getBytes("ISO-8859-1"));
            out.flush();
            InputStream in = s.getInputStream();
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            byte[] buf = new byte[1024];
            int n;
            while ((n = in.read(buf)) > 0) {
                bos.write(buf, 0, n);
            }
            return new String(bos.toByteArray(), "UTF-8");
        } finally {
            s.close();
        }
    }

    private static String httpBody(String rawResp) {
        int idx = rawResp.indexOf("\r\n\r\n");
        return (idx >= 0) ? rawResp.substring(idx + 4) : rawResp;
    }

    private static void testAudioFocusServerLazyBindFocusReleaseAndHealth() throws Exception {
        File td = makeTempDir("af6035");
        AudioFocusServer srv = null;
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());

            // 1. Query parser checks
            check(AudioFocusServer.parseQueryInt("conn=167", "conn", 99) == 167, "parse conn=167");
            check(AudioFocusServer.parseQueryInt("a=1&conn=156&b=2", "conn", 99) == 156, "parse conn=156 with siblings");
            check(AudioFocusServer.parseQueryInt("foo=bar", "conn", 167) == 167, "parse missing conn defaults 167");
            check(AudioFocusServer.parseQueryInt("conn=abc", "conn", 167) == 167, "parse invalid conn defaults 167");

            FakeAudioManagement fakeAm = new FakeAudioManagement();
            FakeAudioDsiProxy fakeProxy = new FakeAudioDsiProxy(fakeAm);

            srv = new AudioFocusServer(null, null, 0);
            srv.focusReqWaitMs = 200L;
            srv.focusFadeWaitMs = 200L;
            srv.releaseWaitMs = 200L;
            srv.releaseSettleMs = 5L;
            srv.restoreWaitMs = 150L;
            srv.pollStepMs = 5L;
            srv.setTestHooks(fakeProxy, IccoaBridgeTest.class.getClassLoader());
            srv.start();

            int port = srv.getBoundPort();
            check(port > 0, "AudioFocusServer bound ephemeral port > 0");

            // 2. Strict lazy-bind check: start() + /health + /audio/release MUST NOT touch DSIProxy!
            check(!srv.isBound(), "MUST NOT bind DSIAudioManagement on start()");
            check(fakeProxy.getServiceCount == 0, "getServiceCount == 0 before /audio/focus");

            String h0 = httpGetLocal(port, "/health");
            check(h0.indexOf("200 OK") >= 0, "/health returns HTTP 200");
            check("OK: bound=false active=-1 ent=-1 held=-1".equals(httpBody(h0)),
                "/health before focus: " + httpBody(h0));
            check(!srv.isBound() && fakeProxy.getServiceCount == 0, "/health MUST NOT trigger lazy bind");

            String r0 = httpGetLocal(port, "/audio/release");
            check(r0.indexOf("200 OK") >= 0 && httpBody(r0).indexOf("OK: released=0") == 0,
                "/audio/release before focus returns OK: released=0, got " + httpBody(r0));
            check(!srv.isBound() && fakeProxy.getServiceCount == 0, "/audio/release MUST NOT trigger lazy bind");

            // 3. First /audio/focus?conn=167 triggers lazy bind once, invokes req(167,0,0) -> fade(167,0)
            String f167 = httpGetLocal(port, "/audio/focus?conn=167");
            String b167 = httpBody(f167);
            check(f167.indexOf("200 OK") >= 0, "/audio/focus?conn=167 HTTP 200");
            check(b167.indexOf("OK: conn=167") == 0, "focus 167 OK prefix, got: " + b167);
            check(b167.indexOf("err=0") > 0 && b167.indexOf("confirmed=true") > 0, "focus 167 confirmed, got: " + b167);
            check(b167.indexOf("active=167") > 0 && b167.indexOf("ent=167") > 0, "focus 167 active & ent, got: " + b167);
            check(srv.isBound() && fakeProxy.getServiceCount == 1 && fakeProxy.addRespLsnCount == 1
                && fakeAm.setNotifCount == 1, "lazy bind ran exactly once");
            int reqIdx = fakeAm.calls.indexOf("req:167,0,0");
            int fadeIdx = fakeAm.calls.indexOf("fade:167,0");
            check(reqIdx >= 0 && fadeIdx > reqIdx,
                "requestConnection(167,0,0) MUST run before fadeToConnection(167,0), calls=" + fakeAm.calls);

            // 4. /health reflects bound & held state
            String h1 = httpBody(httpGetLocal(port, "/health"));
            check("OK: bound=true active=167 ent=167 held=167".equals(h1), "/health after focus: " + h1);

            // 5. Second /audio/focus?conn=156 reuses existing binding (zero re-bind)
            String b156 = httpBody(httpGetLocal(port, "/audio/focus?conn=156"));
            check(b156.indexOf("OK: conn=156") == 0 && b156.indexOf("err=0 confirmed=true") > 0
                && b156.indexOf("active=156") > 0 && b156.indexOf("ent=156") > 0,
                "focus 156 OK, got: " + b156);
            check(fakeProxy.getServiceCount == 1, "second focus MUST NOT re-bind");

            // 6. Error callback returns ERR: ... err=5 confirmed=false
            fakeAm.failNext167 = true;
            String bErr = httpBody(httpGetLocal(port, "/audio/focus?conn=167"));
            check(bErr.indexOf("ERR: conn=167") == 0 && bErr.indexOf("err=5") > 0
                && bErr.indexOf("confirmed=false") > 0, "errorConnection returns ERR format, got: " + bErr);

            // 7. /audio/release releases heldConn (156) via releaseConnection(156, 0) and restores prevEnt (21)
            String bRel = httpBody(httpGetLocal(port, "/audio/release"));
            check(bRel.indexOf("OK: released=156") == 0, "release returns OK: released=156, got: " + bRel);
            check(fakeAm.calls.indexOf("rel:156,0") >= 0, "releaseConnection(156, 0) invoked, calls=" + fakeAm.calls);
            check(fakeAm.calls.indexOf("req:21,1,0") >= 0, "restored previous native entertainment conn 21");
            check(srv.getHeldConn() == -1, "heldConn cleared after release");

            // 8. Unknown path returns 404
            String r404 = httpGetLocal(port, "/nope");
            check(r404.indexOf("404 Not Found") >= 0 && httpBody(r404).indexOf("ERR:") == 0, "unknown path 404");

            // 9. stop() cleanly unsubscribes DSI listeners
            srv.stop();
            srv = null;
            check(fakeAm.clearNotifCount == 1 && fakeProxy.remRespLsnCount == 1,
                "stop() calls clearNotification & removeResponseListener");
        } finally {
            if (srv != null) srv.stop();
            deleteTree(td);
        }
    }

    private static void testV18AudioFocusServerSpeech168AndCarPlayFix() throws Exception {
        File td = makeTempDir("v18_fix");
        AudioFocusServer srv = null;
        ASLCarPlayFactory.reset();
        SmartPhoneIntegrationGlobalProperyAccessor.reset();
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());

            // 1. AudioFocusServer :6035 conn=168 (TEL6 speech) acquire & single-conn release without touching 167!
            FakeAudioManagement fakeAm = new FakeAudioManagement();
            FakeAudioDsiProxy fakeProxy = new FakeAudioDsiProxy(fakeAm);
            srv = new AudioFocusServer(null, null, 0);
            srv.focusReqWaitMs = 200L;
            srv.focusFadeWaitMs = 200L;
            srv.releaseWaitMs = 200L;
            srv.releaseSettleMs = 5L;
            srv.restoreWaitMs = 150L;
            srv.pollStepMs = 5L;
            srv.setTestHooks(fakeProxy, IccoaBridgeTest.class.getClassLoader());
            srv.start();
            int port = srv.getBoundPort();
            check(port > 0, "v1.8 AudioFocusServer bound");

            // Acquire ent=167 first
            String b167 = httpBody(httpGetLocal(port, "/audio/focus?conn=167"));
            check(b167.indexOf("OK: conn=167") == 0 && srv.getHeldConn() == 167, "167 acquired");

            // Acquire speech conn=168: active=168, ent stays 167, heldConn stays 167, heldSpeechConn=168
            String b168 = httpBody(httpGetLocal(port, "/audio/focus?conn=168"));
            check(b168.indexOf("OK: conn=168") == 0 && b168.indexOf("active=168") > 0
                && b168.indexOf("ent=167") > 0, "focus 168 OK preserving ent=167, got: " + b168);
            check(srv.getHeldConn() == 167 && srv.getHeldSpeechConn() == 168,
                "heldConn=167 & heldSpeechConn=168");

            // Single-conn release /audio/release?conn=168 releases ONLY 168 (keeps heldConn=167, zero prevEnt restore!)
            int callsBefore = fakeAm.calls.size();
            String r168 = httpBody(httpGetLocal(port, "/audio/release?conn=168"));
            check(r168.indexOf("OK: released=168") == 0 && r168.indexOf("ent=167") > 0,
                "single-conn release 168 OK, got: " + r168);
            check(srv.getHeldConn() == 167 && srv.getHeldSpeechConn() == -1,
                "167 MUST remain held after /audio/release?conn=168");
            check(fakeAm.calls.subList(callsBefore, fakeAm.calls.size()).indexOf("rel:168,0") >= 0,
                "releaseConnection(168, 0) called");
            check(fakeAm.calls.subList(callsBefore, fakeAm.calls.size()).indexOf("rel:167,0") < 0,
                "releaseConnection(167, 0) MUST NOT be called on ?conn=168");
            check(fakeAm.calls.subList(callsBefore, fakeAm.calls.size()).indexOf("req:21,1,0") < 0,
                "prevEnt MUST NOT be restored on ?conn=168");

            // Simulated pauseConn(168) by HFP 104: returns ERR confirmed=false ev=pauseConn(168), cleans up 168, keeps 167!
            int callsBeforePause = fakeAm.calls.size();
            fakeAm.pauseNext168 = true;
            String p168 = httpBody(httpGetLocal(port, "/audio/focus?conn=168"));
            check(p168.indexOf("ERR: conn=168") == 0 && p168.indexOf("ev=pauseConn(168)") > 0
                && p168.indexOf("confirmed=false") > 0 && p168.indexOf("active=104") > 0,
                "pauseConn(168) cleanly reported, got: " + p168);
            check(fakeAm.calls.subList(callsBeforePause, fakeAm.calls.size()).indexOf("rel:168,0") >= 0,
                "pauseConn(168) MUST immediately release 168 from DSI stack");
            check(srv.getHeldConn() == 167 && srv.getHeldSpeechConn() == -1,
                "pauseConn(168) MUST leave heldConn=167 intact");

            // v1.8.0 P0 REGRESSION: startConnection(168) WITHOUT fadedIn/active=168 (timeout under HFP 104)
            // MUST return ERR confirmed=false, immediately call rel:168,0 (zero ghost 168!), and keep heldConn=167!
            int callsBeforeTimeout = fakeAm.calls.size();
            fakeAm.startOnlyNoFade168 = true;
            String t168 = httpBody(httpGetLocal(port, "/audio/focus?conn=168"));
            check(t168.indexOf("ERR: conn=168") == 0 && t168.indexOf("confirmed=false") > 0
                && t168.indexOf("active=104") > 0,
                "startConnection(168)-only timeout MUST return ERR confirmed=false active=104, got: " + t168);
            check(fakeAm.calls.subList(callsBeforeTimeout, fakeAm.calls.size()).indexOf("rel:168,0") >= 0,
                "unconfirmed startConnection(168) MUST immediately call releaseConnection(168, 0)");
            check(srv.getHeldConn() == 167 && srv.getHeldSpeechConn() == -1,
                "unconfirmed 168 MUST NOT leak heldSpeechConn and MUST keep heldConn=167");

            srv.stop();
            srv = null;

            // v1.8.0 P0 REGRESSION: Coexistence with VWTouaregPlus (:6030 holding ent=167 while :6035 holds ONLY 168):
            // srv2.stop() MUST release ONLY conn=168 and MUST NEVER release ent=167 or restore prevEnt!
            FakeAudioManagement fakeAm2 = new FakeAudioManagement();
            fakeAm2.initialEntConn = 167;
            fakeAm2.curEntConn = 167;
            fakeAm2.activeConnOverride = 104;
            FakeAudioDsiProxy fakeProxy2 = new FakeAudioDsiProxy(fakeAm2);
            AudioFocusServer srv2 = new AudioFocusServer(null, null, 0);
            srv2.focusReqWaitMs = 200L;
            srv2.focusFadeWaitMs = 200L;
            srv2.releaseWaitMs = 200L;
            srv2.releaseSettleMs = 5L;
            srv2.restoreWaitMs = 150L;
            srv2.pollStepMs = 5L;
            srv2.setTestHooks(fakeProxy2, IccoaBridgeTest.class.getClassLoader());
            srv2.start();
            try {
                int port2 = srv2.getBoundPort();
                String s168 = httpBody(httpGetLocal(port2, "/audio/focus?conn=168"));
                check(s168.indexOf("OK: conn=168") == 0 && s168.indexOf("active=168") > 0
                    && s168.indexOf("ent=167") > 0, "coexist :6035 speech 168 OK, got: " + s168);
                check(srv2.getHeldConn() == -1 && srv2.getHeldSpeechConn() == 168,
                    "coexist mode: heldConn==-1 (:6030 owns 167) and heldSpeechConn==168");

                int callsBeforeStop = fakeAm2.calls.size();
                srv2.stop();
                List stopCalls = fakeAm2.calls.subList(callsBeforeStop, fakeAm2.calls.size());
                check(stopCalls.indexOf("rel:168,0") >= 0, "stop() releases ONLY heldSpeechConn=168, calls=" + stopCalls);
                check(stopCalls.indexOf("rel:167,0") < 0, "stop() MUST NOT steal/release :6030's ent=167, calls=" + stopCalls);
                check(stopCalls.indexOf("req:21,1,0") < 0, "stop() MUST NOT restore prevEnt when only 168 was held");
                srv2 = null;
            } finally {
                if (srv2 != null) srv2.stop();
            }

            // 2. P1-3: ASLCarPlayServices.isReady()==false prevents boot-time NPE & recovers instantly on ready=true!
            UdpTouchForwarder udp = new UdpTouchForwarder(td.getPath());
            CarlifeNativeHost host = new CarlifeNativeHost(null, null, udp, td.getPath());

            ASLCarPlayFactory.ready = false;
            ASLCarPlayFactory.throwNpeOnIsActive = true;
            ASLCarPlayFactory.carPlayActive = false;
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState = 0;

            host.poll(1000L, false);
            check(!host.isRealDeviceBusy(), "isReady==false reports not busy");
            check(ASLCarPlayFactory.isReadyCalls == 1 && ASLCarPlayFactory.isActiveCalls == 0,
                "isReady()==false MUST skip isCarPlayActive() with ZERO NPE!");

            // CarPlay initializes immediately on next probe (ZERO 10s/30s backoff!)
            ASLCarPlayFactory.ready = true;
            ASLCarPlayFactory.throwNpeOnIsActive = false;
            ASLCarPlayFactory.carPlayActive = true;
            host.poll(3000L, false);
            check(host.isRealDeviceBusy() && "asl_carplay".equals(host.getRealBusySource()),
                "ASL recovers immediately when isReady() flips true");

            // 3. P1-3: SPIAccessor stale unplugged-iPhone false-positive suppression
            ASLCarPlayFactory.carPlayActive = false;

            // 3a. Empty tempDsiDevicelist [] after iPhone unplug with stale curDev & stale st=STARTED(2)
            SmartPhoneIntegrationGlobalProperyAccessor.dsiConnectionState =
                CarlifeNativeHost.DEVICECONNECTIONSTATE_STARTED;
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(1, "iPhone", "AA:BB:CC:DD");
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[0];
            host.poll(5000L, false);
            check(!host.isRealDeviceBusy(), "empty tempDsiDevicelist [] after unplug MUST suppress stale busy=true!");

            // 3b. Stale curDev(id=1) NOT present in non-empty tempDsiDevicelist([id=2])
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[] {
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(2, "Other", "22:33:44:55")
            };
            host.poll(7000L, false);
            check(!host.isRealDeviceBusy(), "unplugged curDev(id=1) missing from tempDsiDevicelist MUST suppress!");

            // 3c. currentConnectionState == CONST_CONNECTIONSTATE_IDLE(0) suppresses stale dsiConnectionState=2
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[] {
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(1, "iPhone", "AA:BB:CC:DD")
            };
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectionState =
                SmartPhoneIntegrationGlobalProperyAccessor.CONST_CONNECTIONSTATE_IDLE;
            host.poll(9000L, false);
            check(!host.isRealDeviceBusy(), "CONST_CONNECTIONSTATE_IDLE MUST suppress stale dsiConnectionState!");

            // 3d. curDev==null && tempDsiDevicelist==null with stale st=2 -> MUST return false
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectionState = -1;
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDevice = null;
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = null;
            host.poll(11000L, false);
            check(!host.isRealDeviceBusy(), "lone stale dsiConnectionState=2 with no device/list MUST NOT report busy!");

            // 3e. Real active iPhone wrapped in DeviceASLExtended + present in tempDsiDevicelist -> MUST detect!
            SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice realIphone =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeDevice(7, "iPhone16", "EE:FF:00:11");
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectedDeviceASLExtended =
                new SmartPhoneIntegrationGlobalProperyAccessor.FakeExtendedDevice(realIphone);
            SmartPhoneIntegrationGlobalProperyAccessor.tempDsiDevicelist = new Object[] { realIphone };
            SmartPhoneIntegrationGlobalProperyAccessor.currentConnectionState = 2;
            host.poll(13000L, false);
            check(host.isRealDeviceBusy() && host.getRealBusyDevId() == 7
                && "spi_accessor".equals(host.getRealBusySource()),
                "active DeviceASLExtended iPhone in tempDsiDevicelist MUST be detected (devId=7)!");

            udp.close();
        } finally {
            if (srv != null) srv.stop();
            ASLCarPlayFactory.reset();
            SmartPhoneIntegrationGlobalProperyAccessor.reset();
            deleteTree(td);
        }
    }

    private static void testV19AudioFocusHfpYieldRestorePrebindAndStats() throws Exception {
        File td = makeTempDir("v19_hfp");
        AudioFocusServer srv = null;
        AudioFocusServer srv2 = null;
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());

            // 1. Prebind + Tier 1 BT HFP yield + TEL6/168 success + stats + restore + stop() safety restore
            FakeAudioManagement am = new FakeAudioManagement();
            am.initialEntConn = 167;
            am.curEntConn = 167;
            am.activeConnOverride = 104;
            am.hfpBlocked104 = true;

            FakeBluetooth bt = new FakeBluetooth(am);
            bt.initialDevices = new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "AA:BB:CC:DD:EE:FF", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF)
            };
            FakeAudioDsiProxy proxy = new FakeAudioDsiProxy(am, bt);

            File noYieldFlag = new File(td, "iccoa_no_hfp_yield");
            srv = new AudioFocusServer(null, null, 0);
            srv.focusReqWaitMs = 150L;
            srv.focusFadeWaitMs = 150L;
            srv.releaseWaitMs = 150L;
            srv.releaseSettleMs = 5L;
            srv.restoreWaitMs = 100L;
            srv.hfpYieldWaitMs = 150L;
            srv.hfpDsiReleaseWaitMs = 100L;
            srv.prebindStepMs = 10L;
            srv.pollStepMs = 5L;
            srv.noHfpYieldFlagPath = noYieldFlag.getPath();
            srv.setTestHooks(proxy, IccoaBridgeTest.class.getClassLoader());
            srv.start();
            srv.startPrebind();
            int port = srv.getBoundPort();
            check(port > 0, "v1.9 AudioFocusServer bound");

            // Wait for background prebind to bind both DSIAudioManagement and read-only DSIBluetooth
            long dl = System.currentTimeMillis() + 2000L;
            while (System.currentTimeMillis() < dl && (!srv.isBound() || !srv.isBtBound())) {
                Thread.sleep(10L);
            }
            check(srv.isBound() && srv.isBtBound(), "startPrebind() MUST prebind AM and read-only BT");
            check(bt.setNotifCount == 1, "DSIBluetooth read-only setNotification called once");

            // /health keeps exact backward-compatible format; /audio/stats & /health?verbose=1 expose v1.9 telemetry
            String h0 = httpBody(httpGetLocal(port, "/health"));
            check("OK: bound=true active=104 ent=167 held=-1".equals(h0), "backward-compatible /health: " + h0);
            String st0 = httpBody(httpGetLocal(port, "/audio/stats"));
            check(st0.indexOf("btBound=true") > 0 && st0.indexOf("btHfp=present") > 0
                && st0.indexOf("yldActive=false") > 0, "/audio/stats before call: " + st0);
            String hv0 = httpBody(httpGetLocal(port, "/health?verbose=1"));
            check(hv0.indexOf("spReq=0") > 0 && hv0.indexOf("btHfp=present") > 0, "/health?verbose=1 matches stats: " + hv0);

            // Step A: Initial /audio/focus?conn=168 blocked by OEM BT HFP (conn=104)
            String f168Block = httpBody(httpGetLocal(port, "/audio/focus?conn=168"));
            check(f168Block.indexOf("ERR: conn=168") == 0 && f168Block.indexOf("ev=pauseConn(168)") > 0
                && f168Block.indexOf("active=104") > 0, "initial 168 blocked by HFP 104: " + f168Block);

            // Step B: Escape hatch flag /tmp/iccoa_no_hfp_yield disables yield safely with 0 BT calls
            writeText(noYieldFlag, "1\n");
            String yDis = httpBody(httpGetLocal(port, "/audio/hfp_yield"));
            check(yDis.indexOf("ERR: hfp_yield disabled_by_flag") == 0, "flag disables hfp_yield: " + yDis);
            check(bt.calls.indexOf("btDisc:AA:BB:CC:DD:EE:FF:16") < 0, "0 BT disconnect when disabled by flag");
            noYieldFlag.delete();

            // Step C: /audio/hfp_yield runs Tier 1 BT suspend + disconnectService (no pairing deletion!) -> clears 104
            String yOk = httpBody(httpGetLocal(port, "/audio/hfp_yield"));
            check(yOk.indexOf("OK: yielded=true") == 0 && yOk.indexOf("cleared=true") > 0
                && yOk.indexOf("method=bt") > 0 && yOk.indexOf("active=167") > 0,
                "Tier 1 BT hfp_yield clears 104: " + yOk);
            check(bt.calls.indexOf("btSuspend:true") >= 0, "requestReconnectSuspend(true) called");
            check(bt.calls.indexOf("btDisc:AA:BB:CC:DD:EE:FF:16") >= 0, "requestDisconnectService(mac, HFP) called");

            // Step D: Re-probe /audio/focus?conn=168 now succeeds cleanly with active=168 ent=167!
            String f168Ok = httpBody(httpGetLocal(port, "/audio/focus?conn=168"));
            check(f168Ok.indexOf("OK: conn=168") == 0 && f168Ok.indexOf("confirmed=true") > 0
                && f168Ok.indexOf("active=168") > 0 && f168Ok.indexOf("ent=167") > 0,
                "168 succeeds immediately after hfp_yield: " + f168Ok);
            check(srv.getHeldSpeechConn() == 168 && srv.getHeldConn() == -1, "only heldSpeechConn=168 owned");

            // Check /audio/stats counters & first-packet timestamps
            String st1 = httpBody(httpGetLocal(port, "/audio/stats"));
            check(st1.indexOf("req=2") > 0 && st1.indexOf("ok=1") > 0 && st1.indexOf("err=1") > 0
                && st1.indexOf("spReq=2") > 0 && st1.indexOf("spOk=1") > 0
                && st1.indexOf("yld=2") > 0 && st1.indexOf("yldOk=1") > 0
                && st1.indexOf("yldActive=true") > 0 && st1.indexOf("firstSpReqMs=-1") < 0
                && st1.indexOf("firstSpOkMs=-1") < 0, "v1.9 telemetry counters accurate: " + st1);

            // Step E: Release 168 & /audio/hfp_restore reconnects BT HFP cleanly
            String r168 = httpBody(httpGetLocal(port, "/audio/release?conn=168"));
            check(r168.indexOf("OK: released=168") == 0, "release 168 OK: " + r168);
            String rstOk = httpBody(httpGetLocal(port, "/audio/hfp_restore"));
            check(rstOk.indexOf("OK: restored=true") == 0, "hfp_restore OK: " + rstOk);
            check(bt.calls.indexOf("btSuspend:false") >= 0, "requestReconnectSuspend(false) called");
            check(bt.calls.indexOf("btConn:AA:BB:CC:DD:EE:FF:16") >= 0, "requestConnectService(mac, HFP) called");
            // Second restore is idempotent no-op
            String rstNoop = httpBody(httpGetLocal(port, "/audio/hfp_restore"));
            check(rstNoop.indexOf("OK: restored=false reason=not_yielded") == 0, "idempotent hfp_restore: " + rstNoop);

            // Step F: stop() automatically restores BT HFP if daemon exited mid-call without explicit /audio/hfp_restore
            am.hfpBlocked104 = true;
            am.listener.updateActiveConnection(104, 0, 1);
            String yAgain = httpBody(httpGetLocal(port, "/audio/hfp_yield"));
            check(yAgain.indexOf("cleared=true") > 0, "second hfp_yield OK");
            int btCallsBeforeStop = bt.calls.size();
            srv.stop();
            srv = null;
            List postStopBt = bt.calls.subList(btCallsBeforeStop, bt.calls.size());
            check(postStopBt.indexOf("btSuspend:false") >= 0 && postStopBt.indexOf("btConn:AA:BB:CC:DD:EE:FF:16") >= 0,
                "stop() MUST auto-restore yielded BT HFP, calls=" + postStopBt);
            check(bt.clearNotifCount == 1, "stop() unsubscribes DSIBluetooth listener");

            // 2. Tier 2 fallback: when DSIBluetooth is unavailable (null), in-JVM DSIAudioManagement releaseConnection clears 104!
            FakeAudioManagement am2 = new FakeAudioManagement();
            am2.initialEntConn = 167;
            am2.curEntConn = 167;
            am2.activeConnOverride = 104;
            am2.hfpBlocked104 = true;
            FakeAudioDsiProxy proxy2 = new FakeAudioDsiProxy(am2, null);

            srv2 = new AudioFocusServer(null, null, 0);
            srv2.focusReqWaitMs = 150L;
            srv2.focusFadeWaitMs = 150L;
            srv2.hfpYieldWaitMs = 100L;
            srv2.hfpDsiReleaseWaitMs = 150L;
            srv2.pollStepMs = 5L;
            srv2.noHfpYieldFlagPath = noYieldFlag.getPath();
            srv2.setTestHooks(proxy2, IccoaBridgeTest.class.getClassLoader());
            srv2.start();
            int port2 = srv2.getBoundPort();

            String yTier2 = httpBody(httpGetLocal(port2, "/audio/hfp_yield"));
            check(yTier2.indexOf("OK: yielded=true") == 0 && yTier2.indexOf("cleared=true") > 0
                && yTier2.indexOf("method=dsi") > 0 && yTier2.indexOf("active=167") > 0,
                "Tier 2 in-JVM DSI release clears 104 when BT unavailable: " + yTier2);
            check(am2.calls.indexOf("rel:104,0") >= 0, "releaseConnection(104,0) invoked in Tier 2");
            String f168Tier2 = httpBody(httpGetLocal(port2, "/audio/focus?conn=168"));
            check(f168Tier2.indexOf("OK: conn=168") == 0 && f168Tier2.indexOf("active=168") > 0,
                "168 succeeds immediately after Tier 2 DSI yield: " + f168Tier2);
            srv2.stop();
            srv2 = null;
        } finally {
            if (srv != null) srv.stop();
            if (srv2 != null) srv2.stop();
            deleteTree(td);
        }
    }

    private static void testV191DualBtPmSessionYieldResubAndRestore() throws Exception {
        File td = makeTempDir("v191_btpm");
        AudioFocusServer srv = null;
        AudioFocusServer srvPm = null;
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());

            // 1. Dual binding (DSIBluetooth + DSIPhoneManager simultaneously!), exact 1-attr subscribe,
            //    delayed prebind resubscribe recovery when early boot bind yields 0 callbacks!
            FakeAudioManagement am = new FakeAudioManagement();
            am.initialEntConn = 167;
            am.curEntConn = 167;
            FakeBluetooth bt = new FakeBluetooth(am);
            bt.deliverOnFirstSub = false; // simulates early +0.6s boot before BT daemon sends snapshot!
            bt.initialDevices = new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "11:22:33:44:55:66", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF)
            };
            FakePhoneManager pm = new FakePhoneManager(am);
            pm.deliverOnFirstSub = false;
            pm.initialDevices = new Device[] {
                new Device("DEV-S26U", "11:22:33:44:55:66", DSIPhoneManager.SERVICESTATE_CONNECTED)
            };
            FakeAudioDsiProxy proxy = new FakeAudioDsiProxy(am, bt, pm);

            File noSessFlag = new File(td, "iccoa_no_session_hfp_yield");
            File noAllFlag = new File(td, "iccoa_no_hfp_yield");
            srv = new AudioFocusServer(null, null, 0);
            srv.prebindInitDelayMs = 5L;
            srv.prebindStepMs = 10L;
            srv.prebindResubDelayMs = 40L;
            srv.resubMinGapMs = 10L;
            srv.btSnapshotWaitMs = 50L;
            srv.pollStepMs = 5L;
            srv.noHfpYieldFlagPath = noAllFlag.getPath();
            srv.noSessionHfpYieldFlagPath = noSessFlag.getPath();
            srv.setTestHooks(proxy, IccoaBridgeTest.class.getClassLoader());
            srv.start();
            srv.startPrebind();
            int port = srv.getBoundPort();

            // Wait for delayed prebind resubscribe to deliver BOTH snapshots!
            long dl = System.currentTimeMillis() + 2500L;
            while (System.currentTimeMillis() < dl && (srv.getBtListCbCount() < 1 || srv.getPmListCbCount() < 1)) {
                Thread.sleep(10L);
            }
            check(srv.isBound() && srv.isBtBound() && srv.isPmBound(),
                "BOTH DSIBluetooth and DSIPhoneManager MUST bind simultaneously!");
            check(bt.lastSubscribedAttrs != null && bt.lastSubscribedAttrs.length == 1
                && bt.lastSubscribedAttrs[0] == DSIBluetooth.ATTR_TRUSTEDDEVICES,
                "DSIBluetooth MUST subscribe ONLY ATTR_TRUSTEDDEVICES (never PIM/DISCOVERED)!");
            check(pm.lastSubscribedAttrs != null && pm.lastSubscribedAttrs.length == 1
                && pm.lastSubscribedAttrs[0] == DSIPhoneManager.ATTR_KNOWNDEVICES,
                "DSIPhoneManager MUST subscribe ONLY ATTR_KNOWNDEVICES!");
            check(bt.setNotifCount >= 2 && pm.setNotifCount >= 2,
                "Delayed prebind resubscribe MUST re-issue setNotification when early boot got 0 callbacks!");
            check(srv.getBtListCbCount() >= 1 && srv.getPmListCbCount() >= 1, "Both BT and PM callbacks delivered");

            // /tmp/iccoa_no_session_hfp_yield disables ONLY mode=session
            writeText(noSessFlag, "1\n");
            String ySessDis = httpBody(httpGetLocal(port, "/audio/hfp_yield?mode=session"));
            check(ySessDis.indexOf("ERR: hfp_yield disabled_by_flag") == 0,
                "no_session flag blocks mode=session: " + ySessDis);
            noSessFlag.delete();

            // mode=session executes Tier 1 ONLY (NEVER calls DSIAudioManagement.releaseConnection!)
            int amCallsBefore = am.calls.size();
            String ySessOk = httpBody(httpGetLocal(port, "/audio/hfp_yield?mode=session"));
            check(ySessOk.indexOf("OK: yielded=true") == 0 && ySessOk.indexOf("mode=session") > 0
                && ySessOk.indexOf("method=bt") > 0, "mode=session Tier 1 OK: " + ySessOk);
            check(bt.calls.indexOf("btSuspend:true") >= 0 && bt.calls.indexOf("btDisc:11:22:33:44:55:66:16") >= 0,
                "mode=session called BT suspend + disconnectService");
            check(am.calls.size() == amCallsBefore,
                "mode=session MUST NEVER invoke DSIAudioManagement.releaseConnection! calls=" + am.calls);

            // Restore reconnects BT cleanly
            String rst1 = httpBody(httpGetLocal(port, "/audio/hfp_restore"));
            check(rst1.indexOf("OK: restored=true") == 0, "session restore OK: " + rst1);
            check(bt.calls.indexOf("btSuspend:false") >= 0 && bt.calls.indexOf("btConn:11:22:33:44:55:66:16") >= 0,
                "restore called BT suspend(false) + connectService");
            srv.stop();
            srv = null;
            check(bt.clearNotifCount == 1 && pm.clearNotifCount == 1, "stop() cleans up BOTH BT and PM listeners");

            // 2. DSIPhoneManager-only path (DSIBluetooth empty, DSIPhoneManager delivers active HFP Device!)
            FakeAudioManagement am2 = new FakeAudioManagement();
            am2.initialEntConn = 167;
            am2.curEntConn = 167;
            FakePhoneManager pm2 = new FakePhoneManager(am2);
            pm2.deliverOnFirstSub = false; // forces on-demand resubscribe inside /audio/hfp_yield!
            pm2.initialDevices = new Device[] {
                new Device("PM-S26U-ID", "77:88:99:AA:BB:CC", DSIPhoneManager.SERVICESTATE_CONNECTED)
            };
            FakeAudioDsiProxy proxy2 = new FakeAudioDsiProxy(am2, null, pm2);
            srvPm = new AudioFocusServer(null, null, 0);
            srvPm.resubMinGapMs = 5L;
            srvPm.btSnapshotWaitMs = 100L;
            srvPm.pollStepMs = 5L;
            srvPm.noHfpYieldFlagPath = noAllFlag.getPath();
            srvPm.noSessionHfpYieldFlagPath = noSessFlag.getPath();
            srvPm.setTestHooks(proxy2, IccoaBridgeTest.class.getClassLoader());
            srvPm.start();
            int port2 = srvPm.getBoundPort();

            String yPm = httpBody(httpGetLocal(port2, "/audio/hfp_yield?mode=session"));
            check(yPm.indexOf("OK: yielded=true") == 0 && yPm.indexOf("method=pm") > 0,
                "DSIPhoneManager on-demand resubscribe + Tier 1b disconnect OK: " + yPm);
            check(pm2.calls.indexOf("pmSuspend:true") >= 0 && pm2.calls.indexOf("pmDisc:PM-S26U-ID:1") >= 0,
                "DSIPhoneManager disconnectService invoked, calls=" + pm2.calls);

            String stPm = httpBody(httpGetLocal(port2, "/audio/stats"));
            check(stPm.indexOf("pmBound=true") > 0 && stPm.indexOf("pmCb=1") > 0
                && stPm.indexOf("yldActive=true") > 0, "stats expose pmBound & pmCb: " + stPm);

            String rstPm = httpBody(httpGetLocal(port2, "/audio/hfp_restore"));
            check(rstPm.indexOf("OK: restored=true") == 0, "PM restore OK: " + rstPm);
            check(pm2.calls.indexOf("pmSuspend:false") >= 0 && pm2.calls.indexOf("pmConn:PM-S26U-ID:1") >= 0,
                "DSIPhoneManager connectService invoked on restore, calls=" + pm2.calls);
            srvPm.stop();
            srvPm = null;

            // 3. BOTH DSIBluetooth (no connected devices) + DSIPhoneManager (non-MAC uniqueDeviceID ONLY, mac==null)
            //    -> Tier 1a MUST NOT feed "DEV_UUID_123" to DSIBluetooth; MUST invoke Tier 1b DSIPhoneManager directly!
            FakeAudioManagement am3 = new FakeAudioManagement();
            am3.initialEntConn = 167;
            am3.curEntConn = 167;
            FakeBluetooth bt3 = new FakeBluetooth(am3);
            bt3.initialDevices = new TrustedDevice[0];
            FakePhoneManager pm3 = new FakePhoneManager(am3);
            pm3.initialDevices = new Device[] {
                new Device("DEV_UUID_123", null, DSIPhoneManager.SERVICESTATE_CONNECTED)
            };
            FakeAudioDsiProxy proxy3 = new FakeAudioDsiProxy(am3, bt3, pm3);
            srvPm = new AudioFocusServer(null, null, 0);
            srvPm.resubMinGapMs = 5L;
            srvPm.btSnapshotWaitMs = 50L;
            srvPm.pollStepMs = 5L;
            srvPm.noHfpYieldFlagPath = noAllFlag.getPath();
            srvPm.noSessionHfpYieldFlagPath = noSessFlag.getPath();
            srvPm.setTestHooks(proxy3, IccoaBridgeTest.class.getClassLoader());
            srvPm.start();
            int port3 = srvPm.getBoundPort();

            String yUidOnly = httpBody(httpGetLocal(port3, "/audio/hfp_yield?mode=session"));
            check(yUidOnly.indexOf("OK: yielded=true") == 0 && yUidOnly.indexOf("method=pm") > 0,
                "Non-MAC uniqueDeviceID routes cleanly to Tier 1b PM: " + yUidOnly);
            check(pm3.calls.indexOf("pmSuspend:true") >= 0 && pm3.calls.indexOf("pmDisc:DEV_UUID_123:1") >= 0,
                "PM disconnectService called with DEV_UUID_123, calls=" + pm3.calls);
            for (int ci = 0; ci < bt3.calls.size(); ci++) {
                String c = (String) bt3.calls.get(ci);
                check(c.indexOf("btDisc:") < 0 && c.indexOf("DEV_UUID_123") < 0,
                    "DSIBluetooth MUST NOT receive non-MAC uniqueDeviceID! bt3.calls=" + bt3.calls);
            }

            String rstUidOnly = httpBody(httpGetLocal(port3, "/audio/hfp_restore"));
            check(rstUidOnly.indexOf("OK: restored=true") == 0, "PM-only restore OK: " + rstUidOnly);
            check(pm3.calls.indexOf("pmSuspend:false") >= 0 && pm3.calls.indexOf("pmConn:DEV_UUID_123:1") >= 0,
                "PM connectService restored DEV_UUID_123, calls=" + pm3.calls);
            for (int ci = 0; ci < bt3.calls.size(); ci++) {
                String c = (String) bt3.calls.get(ci);
                check(c.indexOf("btConn:") < 0 && c.indexOf("DEV_UUID_123") < 0,
                    "DSIBluetooth MUST NOT receive non-MAC restore! bt3.calls=" + bt3.calls);
            }
            srvPm.stop();
            srvPm = null;
        } finally {
            if (srv != null) srv.stop();
            if (srvPm != null) srvPm.stop();
            deleteTree(td);
        }
    }

    private static void testV192StuckConn112ForceReleaseWatchdogAndLateBtYield() throws Exception {
        File td = makeTempDir("v192_112_latebt");
        AudioFocusServer srv = null;
        AudioFocusServer srvLate = null;
        try {
            ProbeLog.setPathsForTest(new File(td, "bridge.log").getPath(), new File(td, "bridge.state").getPath());
            File noAnnFlag = new File(td, "iccoa_no_ann_heal");
            File noSessFlag = new File(td, "iccoa_no_session_hfp_yield");
            File noAllFlag = new File(td, "iccoa_no_hfp_yield");

            // 1. Stuck conn=112: /audio/force_release + /audio/force-release + strict safety allowlist + /audio/status JSON
            FakeAudioManagement am = new FakeAudioManagement();
            am.initialEntConn = 167;
            am.curEntConn = 167;
            am.activeConnOverride = 112;
            am.stuckAnn112 = true;
            FakeAudioDsiProxy proxy = new FakeAudioDsiProxy(am, null, null);

            srv = new AudioFocusServer(null, null, 0);
            srv.forceReleaseWaitMs = 200L;
            srv.releaseSettleMs = 5L;
            srv.pollStepMs = 5L;
            srv.stuckAnnHealDelayMs = 80L;
            srv.stuckAnnRetryCooldownMs = 20L;
            srv.noAnnHealFlagPath = noAnnFlag.getPath();
            srv.setTestHooks(proxy, IccoaBridgeTest.class.getClassLoader());
            srv.start();
            int port = srv.getBoundPort();

            // Bind via /audio/force_release?conn=112
            String fRel = httpBody(httpGetLocal(port, "/audio/force_release?conn=112"));
            check(fRel.indexOf("OK: force_released=112") == 0 && fRel.indexOf("cleared=true") > 0
                && fRel.indexOf("active=167") > 0 && fRel.indexOf("ent=167") > 0,
                "force_release(112) clears stuck 112 and restores active=167: " + fRel);
            check(am.calls.indexOf("rel:112,0") >= 0, "releaseConnection(112,0) invoked");

            // Strict safety allowlist MUST reject CarPlay(162), MUTE_USER(8), BT(21), ICCOA(167), HFP(104), and missing conn!
            int callsBeforeReject = am.calls.size();
            int[] forbidden = new int[] { 162, 8, 21, 20, 167, 156, 104 };
            for (int fi = 0; fi < forbidden.length; fi++) {
                String rej = httpBody(httpGetLocal(port, "/audio/force_release?conn=" + forbidden[fi]));
                check(rej.indexOf("ERR:") == 0 && rej.indexOf("not_allowed_for_force_release") > 0,
                    "force_release MUST reject conn=" + forbidden[fi] + ": " + rej);
            }
            String rejMissing = httpBody(httpGetLocal(port, "/audio/force-release"));
            check(rejMissing.indexOf("ERR: missing conn") == 0, "force-release without conn returns ERR: " + rejMissing);
            check(am.calls.size() == callsBeforeReject, "rejected force_release calls MUST invoke ZERO DSI methods");

            // Simulate stuck 112 dropping to idle (122) on release while BT (ent=21) is underlying ->
            // watchdog MUST wait >= stuckAnnHealDelayMs, respect /tmp/iccoa_no_ann_heal, then auto-release & fadeTo(21)!
            am.curEntConn = 21;
            am.annReleaseDropsToIdle = true;
            am.stuckAnn112 = true;
            am.listener.updateActiveEntertainmentConnection(21, 1, 1);
            am.listener.updateActiveConnection(112, 0, 1);

            // Too early (< 80ms) -> MUST NOT heal normal short SDS TTS!
            check(!srv.checkStuckAnnOnce(), "watchdog MUST NOT fire before stuckAnnHealDelayMs");

            // Past threshold, but escape hatch flag exists -> MUST NOT heal!
            srv.setActiveConnSinceMsForTest(System.currentTimeMillis() - 500L);
            writeText(noAnnFlag, "1\n");
            check(!srv.checkStuckAnnOnce(), "watchdog MUST respect /tmp/iccoa_no_ann_heal escape flag");
            noAnnFlag.delete();

            // Now allow watchdog -> auto-releases 112 AND nudges fadeToConnection(21, 1) so BT resumes!
            check(srv.checkStuckAnnOnce(), "watchdog MUST auto-heal stuck conn=112 past threshold");
            check(srv.getStuckAnnHealCount() == 1 && srv.getActiveConn() == 21,
                "watchdog healed 112 and restored BT activeConn=21 (got active=" + srv.getActiveConn() + ")");
            check(am.calls.indexOf("fade:21,1") >= 0, "nudge fadeToConnection(21,1) called when release dropped to 122: " + am.calls);

            // Verify /audio/status JSON & /audio/stats expose new v1.9.2 diagnostics
            String stJson = httpBody(httpGetLocal(port, "/audio/status"));
            check(stJson.indexOf("\"bound\":true") > 0 && stJson.indexOf("\"activeConn\":21") > 0
                && stJson.indexOf("\"forceRelOk\":2") > 0 && stJson.indexOf("\"stuckAnnHeals\":1") > 0,
                "/audio/status JSON valid: " + stJson);
            String statsTxt = httpBody(httpGetLocal(port, "/audio/stats"));
            check(statsTxt.indexOf("fRel=2/2") > 0 && statsTxt.indexOf("annHeal=1") > 0,
                "/audio/stats includes fRel & annHeal: " + statsTxt);
            srv.stop();
            srv = null;

            // 2. Late-arrival BT HFP guard (defeats +63s/+65.4s BT auto-connect stealing focus from ICCOA!)
            FakeAudioManagement am2 = new FakeAudioManagement();
            am2.initialEntConn = 167;
            am2.curEntConn = 167;
            FakeBluetooth bt2 = new FakeBluetooth(am2);
            bt2.initialDevices = new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "AA:BB:CC:DD:EE:01", 0) // NOT connected yet at session start!
            };
            FakeAudioDsiProxy proxy2 = new FakeAudioDsiProxy(am2, bt2, null);

            srvLate = new AudioFocusServer(null, null, 0);
            srvLate.btSnapshotWaitMs = 30L;
            srvLate.resubMinGapMs = 5L;
            srvLate.pollStepMs = 5L;
            srvLate.lateBtYieldCooldownMs = 10L;
            srvLate.noHfpYieldFlagPath = noAllFlag.getPath();
            srvLate.noSessionHfpYieldFlagPath = noSessFlag.getPath();
            srvLate.setTestHooks(proxy2, IccoaBridgeTest.class.getClassLoader());
            srvLate.start();
            int port2 = srvLate.getBoundPort();

            // Session entry when BT not yet connected -> noop, BUT sessionHfpYieldArmed == true!
            String yNoop = httpBody(httpGetLocal(port2, "/audio/hfp_yield?mode=session"));
            check(yNoop.indexOf("OK: yielded=noop") == 0 && yNoop.indexOf("armed=true") > 0,
                "early session hfp_yield returns noop + armed=true: " + yNoop);
            check(srvLate.isSessionHfpYieldArmed(), "sessionHfpYieldArmed MUST be true after noop");

            // While CarPlay (conn=162) is active, late BT arrival MUST NOT disconnect BT!
            am2.listener.updateActiveConnection(162, 0, 1);
            am2.listener.updateActiveEntertainmentConnection(162, 0, 1);
            bt2.listener.updateTrustedDevices(new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "AA:BB:CC:DD:EE:01", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF)
            }, 1);
            Thread.sleep(60L);
            check(srvLate.getLateBtYieldCount() == 0 && bt2.calls.indexOf("btDisc:AA:BB:CC:DD:EE:01:16") < 0,
                "late BT guard MUST NOT fire while CarPlay (162) is active!");

            // Once ICCOA (167) is active and BT HFP arrives -> automatically yields BT HFP off callback thread!
            am2.listener.updateActiveConnection(167, 0, 1);
            am2.listener.updateActiveEntertainmentConnection(167, 0, 1);
            bt2.listener.updateTrustedDevices(new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "AA:BB:CC:DD:EE:01", DSIBluetooth.SERVICETYPE_TELEPHONY_HFP_HF)
            }, 1);
            long dl = System.currentTimeMillis() + 1500L;
            while (System.currentTimeMillis() < dl && bt2.calls.indexOf("btDisc:AA:BB:CC:DD:EE:01:16") < 0) {
                Thread.sleep(10L);
            }
            check(srvLate.getLateBtYieldCount() == 1, "late BT yield counter incremented");
            check(bt2.calls.indexOf("btSuspend:true") >= 0 && bt2.calls.indexOf("btDisc:AA:BB:CC:DD:EE:01:16") >= 0,
                "late-arrival BT HFP automatically disconnected before A2DP hijack: " + bt2.calls);

            // Session exit / restore disarms guard AND restores BT HFP!
            String rstLate = httpBody(httpGetLocal(port2, "/audio/hfp_restore"));
            check(rstLate.indexOf("OK: restored=true") == 0, "restoreHfp reconnects late-yielded BT: " + rstLate);
            check(!srvLate.isSessionHfpYieldArmed(), "restoreHfp disarms sessionHfpYieldArmed");
            check(bt2.calls.indexOf("btSuspend:false") >= 0 && bt2.calls.indexOf("btConn:AA:BB:CC:DD:EE:01:16") >= 0,
                "restoreHfp restored BT connection: " + bt2.calls);

            // Verify noop + restore disarms cleanly with backward-compatible prefix
            String yNoop2 = httpBody(httpGetLocal(port2, "/audio/hfp_yield?mode=session"));
            check(yNoop2.indexOf("OK: yielded=true") == 0, "re-yield OK");
            httpGetLocal(port2, "/audio/hfp_restore");
            bt2.listener.updateTrustedDevices(new TrustedDevice[] {
                new TrustedDevice("S26Ultra", "AA:BB:CC:DD:EE:01", 0)
            }, 1);
            httpGetLocal(port2, "/audio/hfp_yield?mode=session");
            check(srvLate.isSessionHfpYieldArmed(), "re-armed on noop");
            String rstDisarm = httpBody(httpGetLocal(port2, "/audio/hfp_restore"));
            check(rstDisarm.indexOf("OK: restored=false reason=not_yielded") == 0
                && rstDisarm.indexOf("disarmed=true") > 0 && !srvLate.isSessionHfpYieldArmed(),
                "restoreHfp disarms armed-noop cleanly: " + rstDisarm);
            srvLate.stop();
            srvLate = null;
        } finally {
            if (srv != null) srv.stop();
            if (srvLate != null) srvLate.stop();
            deleteTree(td);
        }
    }

    private static void testV2014MicRouteUplink() throws Throwable {
        AudioFocusServer srv = new AudioFocusServer(null, null, 0);
        try {
            FakeAudioManagement am = new FakeAudioManagement();
            FakeAudioDsiProxy dp = new FakeAudioDsiProxy(am, null, null);
            srv.pollStepMs = 5L;
            srv.micRouteWaitMs = 200L;
            srv.micRouteFuseTimeoutMs = 80L;
            srv.setTestHooks(dp, IccoaBridgeTest.class.getClassLoader());
            srv.start();
            int port = srv.getBoundPort();
            check(port > 0, "micRoute server bound");

            // Forbidden conn rejected with 403
            String rForb = httpGetLocal(port, "/mic/route?op=start&conn=162");
            check(rForb.indexOf("403 Forbidden") >= 0 && srv.getMicRouteRejectCount() == 1L,
                "forbidden /mic/route conn=162 rejected: " + rForb);

            // Start conn=169 (MIC6) -> requestConnection ONLY, no fadeToConnection!
            String rStart = httpBody(httpGetLocal(port, "/mic/route?op=start&conn=169"));
            check(rStart.indexOf("OK: mic_route active conn=169") == 0
                && srv.isMicRouteHeld() && srv.getMicRouteConn() == 169,
                "start mic_route 169 OK: " + rStart);
            check(am.calls.contains("req:169,0,0") && am.calls.toString().indexOf("fade") < 0,
                "mic_route uses requestConnection ONLY (no fadeTo): " + am.calls);

            // Reuse idempotent
            String rReuse = httpBody(httpGetLocal(port, "/mic/route?op=start&conn=169"));
            check(rReuse.indexOf("OK: mic_route reused conn=169") == 0,
                "reuse mic_route 169 OK: " + rReuse);

            // JSON status exposes micRoute fields
            String stJson = httpBody(httpGetLocal(port, "/audio/status"));
            check(stJson.indexOf("\"micRouteHeld\":true") >= 0
                && stJson.indexOf("\"micRouteConn\":169") >= 0,
                "status json exposes micRoute fields: " + stJson);

            // Fuse auto-releases stuck route
            srv.setMicRouteSinceMsForTest(System.currentTimeMillis() - 200L);
            check(srv.checkMicRouteFuseOnce(), "mic_route fuse triggered");
            check(!srv.isMicRouteHeld() && srv.getMicRouteFuseCount() == 1L,
                "mic_route fuse cleared held state");

            // Start & explicit stop
            httpBody(httpGetLocal(port, "/mic/route?op=start&conn=159"));
            check(srv.isMicRouteHeld() && srv.getMicRouteConn() == 159, "mic_route 159 active");
            String rStop = httpBody(httpGetLocal(port, "/mic/route?op=stop&conn=159"));
            check(rStop.indexOf("OK: mic_route released=159") == 0 && !srv.isMicRouteHeld(),
                "stop mic_route 159 OK: " + rStop);
        } finally {
            srv.stop();
        }
    }

    public static void main(String[] args) throws Throwable {
        testTouchZoneAndBottomBar();
        testCrossUserEmergencyPanicFallback();
        testUdpAndSteeringKeys();
        testNativeHostIdentityAndFlags();
        testIdleRealCarPlayProbeAndDisconnectRecovery();
        testVirtualDevices9001And9002Excluded();
        testAslCarPlayExceptionFallbackNoSpam();
        testPopupOverlayDecoupledFromViewOccluded();
        testSupervisorWatchdogAndRateLimit();
        testSupervisorRootManagedNoDoubleLaunch();
        testMirrorLinkHiderFourPointAndGuards();
        testMirrorLinkHiderServiceManagerFallbackAndNativeHostCoop();
        testMirrorLinkHiderBypassValveAndExceptionResilience();
        testV17DsiCarplayProbeAndIccoaBrand();
        testAudioFocusServerLazyBindFocusReleaseAndHealth();
        testV18AudioFocusServerSpeech168AndCarPlayFix();
        testV19AudioFocusHfpYieldRestorePrebindAndStats();
        testV191DualBtPmSessionYieldResubAndRestore();
        testV192StuckConn112ForceReleaseWatchdogAndLateBtYield();
        testV2014MicRouteUplink();
        System.out.println("ALL IccoaBridgeTest CHECKS PASSED (" + passed + " assertions)!");
    }
}
