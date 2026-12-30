package app.fluentdisplay.android

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.util.Log
import java.util.concurrent.Executors

/** Discovers Fluent Display hosts via mDNS (service type _fluentdisplay._tcp) using NsdManager. */
class MdnsDiscovery(context: Context, private val onHosts: (List<Host>) -> Unit) {
    data class Host(val name: String, val host: String, val port: Int, val txt: Map<String, String>)

    private val nsd = context.applicationContext.getSystemService(Context.NSD_SERVICE) as NsdManager
    private val lock = Any()
    private val hosts = LinkedHashMap<String, Host>()
    private val resolveExecutor = Executors.newSingleThreadExecutor()
    private var started = false
    private var listener: NsdManager.DiscoveryListener? = null

    fun start() {
        if (started) return
        val discoveryListener = object : NsdManager.DiscoveryListener {
            override fun onDiscoveryStarted(regType: String) {
                Log.i(TAG, "mDNS discovery started: $regType")
            }

            override fun onServiceFound(serviceInfo: NsdServiceInfo) {
                Log.i(TAG, "mDNS found: ${serviceInfo.serviceName}")
                // Serialize resolves; NsdManager allows only a small number in parallel.
                resolveExecutor.execute { resolve(serviceInfo) }
            }

            override fun onServiceLost(serviceInfo: NsdServiceInfo) {
                Log.i(TAG, "mDNS lost: ${serviceInfo.serviceName}")
                val changed: Boolean
                synchronized(lock) {
                    changed = hosts.remove(serviceInfo.serviceName) != null
                }
                if (changed) notifyHosts()
            }

            override fun onDiscoveryStopped(serviceType: String) {
                started = false
            }

            override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {
                Log.w(TAG, "mDNS start failed: $errorCode")
                started = false
            }

            override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {
                Log.w(TAG, "mDNS stop failed: $errorCode")
            }
        }
        listener = discoveryListener
        try {
            nsd.discoverServices(SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, discoveryListener)
            started = true
        } catch (e: Exception) {
            Log.w(TAG, "mDNS discoverServices failed: ${e.message}")
            started = false
        }
    }

    private fun resolve(serviceInfo: NsdServiceInfo) {
        try {
            nsd.resolveService(serviceInfo, object : NsdManager.ResolveListener {
                override fun onResolveFailed(si: NsdServiceInfo, errorCode: Int) {
                    Log.w(TAG, "mDNS resolve failed for ${si.serviceName}: $errorCode")
                }

                override fun onServiceResolved(si: NsdServiceInfo) {
                    val address = si.host?.hostAddress?.substringBefore('%') ?: return
                    val txt = try {
                        si.attributes.mapValues { String(it.value, Charsets.UTF_8) }
                    } catch (_: Exception) {
                        emptyMap()
                    }
                    val host = Host(si.serviceName, address, si.port, txt)
                    Log.i(TAG, "mDNS resolved: ${host.name} -> ${host.host}:${host.port} $txt")
                    synchronized(lock) {
                        hosts[si.serviceName] = host
                    }
                    notifyHosts()
                }
            })
        } catch (e: Exception) {
            Log.w(TAG, "mDNS resolveService exception: ${e.message}")
        }
    }

    private fun notifyHosts() {
        val snapshot = synchronized(lock) { hosts.values.toList() }
        onHosts(snapshot)
    }

    fun stop() {
        if (!started) return
        started = false
        try {
            listener?.let { nsd.stopServiceDiscovery(it) }
        } catch (_: Exception) {
        }
        listener = null
    }

    companion object {
        private const val TAG = "FluentDisplayMdns"
        const val SERVICE_TYPE = "_fluentdisplay._tcp"
    }
}
