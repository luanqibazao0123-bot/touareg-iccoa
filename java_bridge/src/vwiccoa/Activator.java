package vwiccoa;

import java.io.File;
import org.osgi.framework.BundleActivator;
import org.osgi.framework.BundleContext;

/**
 * OSGi BundleActivator for VWICCOABridge v1.9.3 (Touareg CR7 / MH2p P2878 / J9 -jcl:foun11).
 * Independent package (vwiccoa) and OSGi symbolic name (vwiccoa.VWICCOABridge) so it coexists
 * cleanly alongside VWScrcpyBridge (vwsc) and VWClusterNav (vwcn) with zero conflicts.
 */
public final class Activator implements BundleActivator {
    private static final String DISABLE_FILE = "/mnt/app/eso/bin/apps/touareg_iccoa/disable";

    private TouchProbeManager touchManager = null;
    private HmiViewProbe hmiProbe = null;
    private CarlifeNativeHost nativeHost = null;
    private SteeringKeyBridge keyBridge = null;
    private IccoaSupervisor iccoaSup = null;
    private AudioFocusServer audioFocusServer = null;

    public void start(BundleContext ctx) {
        try {
            if (new File(DISABLE_FILE).exists()) {
                ProbeLog.log("VWICCOABridge v1.9.3 disabled via " + DISABLE_FILE);
                return;
            }
            TouchZoneFilter filter = new TouchZoneFilter("/tmp");
            UdpTouchForwarder udp = new UdpTouchForwarder("/tmp");
            hmiProbe = new HmiViewProbe(ctx, "/tmp", 14000L);
            nativeHost = new CarlifeNativeHost(ctx, hmiProbe, udp, "/tmp");
            keyBridge = new SteeringKeyBridge(ctx, hmiProbe, nativeHost, filter, udp, 16000L);
            iccoaSup = new IccoaSupervisor();
            audioFocusServer = new AudioFocusServer(ctx, hmiProbe);
            touchManager = new TouchProbeManager(
                ctx, filter, udp, hmiProbe, nativeHost, keyBridge, iccoaSup,
                "/tmp", 10000L, 200L
            );
            touchManager.start();
            hmiProbe.start();
            keyBridge.start();
            iccoaSup.start();
            audioFocusServer.start();
            audioFocusServer.startPrebind();
        } catch (Throwable t) {
            ProbeLog.log("VWICCOABridge Activator.start err: " + t);
        }
    }

    public void stop(BundleContext ctx) {
        try {
            ProbeLog.log("VWICCOABridge v1.9.3 Activator.stop");
            if (audioFocusServer != null) {
                audioFocusServer.stop();
                audioFocusServer = null;
            }
            if (iccoaSup != null) {
                iccoaSup.stop();
                iccoaSup = null;
            }
            if (keyBridge != null) {
                keyBridge.stop();
                keyBridge = null;
            }
            if (touchManager != null) {
                touchManager.stop();
                touchManager = null;
            }
            if (nativeHost != null) {
                nativeHost.stop();
                nativeHost = null;
            }
            if (hmiProbe != null) {
                hmiProbe.stop();
                hmiProbe = null;
            }
        } catch (Throwable t) {
            ProbeLog.log("VWICCOABridge Activator.stop err: " + t);
        }
    }
}
