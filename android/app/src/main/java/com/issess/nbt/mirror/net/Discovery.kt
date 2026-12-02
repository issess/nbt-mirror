package com.issess.nbt.mirror.net

import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.SocketTimeoutException

/**
 * Listens for the dongle's UDP beacon. Works on whatever network the two
 * share: the dongle's own access point, or the phone's hotspot with the
 * dongle as a client.
 */
class Discovery(private val onFound: (host: String, port: Int, name: String) -> Unit) {
    @Volatile private var running = false
    @Volatile private var socket: DatagramSocket? = null
    private var thread: Thread? = null

    fun start() {
        if (running) return
        running = true
        thread = Thread(::run, "dongle-discovery").apply {
            isDaemon = true
            start()
        }
    }

    fun stop() {
        running = false
        socket?.close()
        thread?.join(1500)
        thread = null
    }

    private fun run() {
        val buf = ByteArray(512)
        while (running) {
            try {
                DatagramSocket(null).use { s ->
                    socket = s
                    s.reuseAddress = true
                    s.soTimeout = 1000
                    s.bind(InetSocketAddress(Proto.BEACON_PORT))
                    while (running) {
                        val packet = DatagramPacket(buf, buf.size)
                        try {
                            s.receive(packet)
                        } catch (_: SocketTimeoutException) {
                            continue
                        }
                        val text = String(packet.data, 0, packet.length, Charsets.UTF_8)
                        val beacon = Proto.parseBeacon(text) ?: continue
                        val host = packet.address?.hostAddress ?: continue
                        onFound(host, beacon.port, beacon.name)
                    }
                }
            } catch (_: IOException) {
                // The port is busy or the socket was closed by stop(); try again shortly.
            }
            socket = null
            if (running) {
                try {
                    Thread.sleep(2000)
                } catch (_: InterruptedException) {
                    return
                }
            }
        }
    }
}
