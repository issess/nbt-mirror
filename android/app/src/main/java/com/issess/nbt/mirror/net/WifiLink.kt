package com.issess.nbt.mirror.net

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiNetworkSpecifier
import android.os.Build

/**
 * Holds on to the Wi-Fi network that leads to the dongle.
 *
 * The dongle's access point has no internet, so Android keeps mobile data as
 * the default network and an ordinary socket would never reach the dongle.
 * Requesting the Wi-Fi network explicitly gives us a [Network] whose socket
 * factory does.
 *
 * With an SSID the app asks the system to join that network for this app only
 * (the user confirms once in a system dialog). Without one, or when that
 * request is refused, whatever Wi-Fi the phone is connected to is used.
 */
class WifiLink(
    context: Context,
    private val ssid: String,
    private val passphrase: String,
    private val onEvent: (String) -> Unit,
) {
    private val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
    private var callback: ConnectivityManager.NetworkCallback? = null

    @Volatile var network: Network? = null
        private set

    /** The access point's own address: the dongle, when it is the access point. */
    @Volatile var gateway: String? = null
        private set

    fun start() {
        if (ssid.isNotEmpty() && request(specific = true)) return
        request(specific = false)
    }

    fun stop() {
        callback?.let {
            try {
                cm.unregisterNetworkCallback(it)
            } catch (_: IllegalArgumentException) {
                // Never registered or already released.
            }
        }
        callback = null
        network = null
        gateway = null
    }

    // @MX:TODO: [AUTO] Not run on a phone yet: the system's join dialog and the fallback to the current Wi-Fi.
    private fun request(specific: Boolean): Boolean {
        val builder = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
        if (specific) {
            try {
                val spec = WifiNetworkSpecifier.Builder().setSsid(ssid)
                if (passphrase.isNotEmpty()) spec.setWpa2Passphrase(passphrase)
                builder.setNetworkSpecifier(spec.build())
            } catch (e: IllegalArgumentException) {
                onEvent("Wi-Fi settings rejected (${e.message}); using the current Wi-Fi")
                return false
            }
        }

        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(net: Network) {
                network = net
                onEvent(if (specific) "joined Wi-Fi $ssid" else "using the current Wi-Fi")
            }

            override fun onLinkPropertiesChanged(net: Network, lp: LinkProperties) {
                gateway = gatewayOf(lp)
            }

            override fun onLost(net: Network) {
                if (network == net) {
                    network = null
                    gateway = null
                    onEvent("Wi-Fi lost")
                }
            }

            override fun onUnavailable() {
                // Only a request for a specific network can fail like this: not found, or refused.
                if (specific && callback === this) {
                    onEvent("could not join Wi-Fi $ssid; using the current Wi-Fi")
                    callback = null
                    request(specific = false)
                }
            }
        }
        return try {
            cm.requestNetwork(builder.build(), cb)
            callback = cb
            true
        } catch (e: RuntimeException) {
            // SecurityException without the permission, or too many requests.
            onEvent("Wi-Fi request failed: ${e.message}")
            false
        }
    }

    private fun gatewayOf(lp: LinkProperties): String? {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            lp.dhcpServerAddress?.hostAddress?.let { return it }
        }
        for (route in lp.routes) {
            val gw = route.gateway ?: continue
            if (route.isDefaultRoute && !gw.isAnyLocalAddress) return gw.hostAddress
        }
        return null
    }
}
