package main

// Local-network discovery (UDP beacons), the latency echo and the STUN lookup for NEXUS Multiplayer.
// Beacons never carry a password. Everything received is size-limited, validated and rate limited,
// and a session's address is the packet's source address, never one written in the payload.

import (
	"crypto/rand"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net"
	"strings"
	"time"
)

// ---------- beacons

func (m *Multiplayer) startBeaconLocked() {
	m.stopBeaconLocked()
	stop := make(chan struct{})
	m.stopBeac = stop
	port, targets := m.beaconPort, m.targets
	stopEcho, _ := m.serveEcho()
	go func() {
		defer stopEcho()
		c, err := net.ListenUDP("udp4", nil)
		if err != nil {
			return
		}
		defer c.Close()
		t := time.NewTicker(mpBeaconEvery)
		defer t.Stop()
		for {
			m.mu.Lock()
			s := m.session
			var pkt []byte
			if s != nil && m.role == "host" {
				pkt, _ = json.Marshal(mpBeacon{M: mpMagic, V: mpProtocol, ID: s.ID, Name: s.Name, Host: s.Host, Title: s.Title, TitleID: s.TitleID,
					Version: s.Version, Players: s.Players, Max: s.Max, Locked: s.Locked, Port: s.Port, Nexus: AppVersion})
			}
			m.mu.Unlock()
			if pkt != nil && len(pkt) <= mpBeaconMax {
				for _, d := range beaconTargets(targets) {
					_, _ = c.WriteToUDP(pkt, &net.UDPAddr{IP: d, Port: port})
				}
			}
			select {
			case <-stop:
				return
			case <-t.C:
			}
		}
	}()
}

func (m *Multiplayer) stopBeaconLocked() {
	if m.stopBeac != nil {
		close(m.stopBeac)
		m.stopBeac = nil
	}
}

// beaconTargets: explicit test targets, else the broadcast address of every IPv4 interface.
func beaconTargets(explicit []string) []net.IP {
	var out []net.IP
	for _, e := range explicit {
		if ip := net.ParseIP(e); ip != nil {
			out = append(out, ip)
		}
	}
	if len(out) > 0 {
		return out
	}
	out = append(out, net.IPv4bcast)
	ifs, _ := net.Interfaces()
	for _, ifc := range ifs {
		if ifc.Flags&net.FlagUp == 0 || ifc.Flags&net.FlagBroadcast == 0 {
			continue
		}
		addrs, _ := ifc.Addrs()
		for _, a := range addrs {
			n, ok := a.(*net.IPNet)
			if !ok || n.IP.To4() == nil {
				continue
			}
			ip := n.IP.To4()
			b := make(net.IP, 4)
			for i := range b {
				b[i] = ip[i] | ^n.Mask[i]
			}
			out = append(out, b)
		}
	}
	return out
}

// Scan listens for sessions for a while (the Multiplayer screen is open). It is a lease: calling
// it again extends it, and when it lapses the listener closes.
func (m *Multiplayer) Scan(d time.Duration) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if d <= 0 || d > time.Minute {
		d = 20 * time.Second
	}
	m.scanUntil = time.Now().Add(d)
	if m.listener != nil {
		return nil
	}
	c, err := net.ListenUDP("udp4", &net.UDPAddr{Port: m.beaconPort})
	if err != nil {
		return errors.New("Could not listen for sessions on this network: another program may be using port " + itoa(m.beaconPort) + ".")
	}
	m.listener = c
	go m.listen(c)
	return nil
}

func (m *Multiplayer) listen(c *net.UDPConn) {
	defer func() {
		m.mu.Lock()
		if m.listener == c {
			m.listener = nil
		}
		m.mu.Unlock()
		c.Close()
	}()
	buf := make([]byte, mpBeaconMax+1)
	for {
		_ = c.SetReadDeadline(time.Now().Add(1 * time.Second))
		n, from, err := c.ReadFromUDP(buf)
		m.mu.Lock()
		lapsed := time.Now().After(m.scanUntil)
		m.mu.Unlock()
		if lapsed {
			return
		}
		if err != nil {
			continue
		}
		if n > mpBeaconMax {
			continue
		}
		m.acceptBeacon(buf[:n], from)
	}
}

// acceptBeacon validates one datagram and records the session it describes.
func (m *Multiplayer) acceptBeacon(b []byte, from *net.UDPAddr) {
	m.mu.Lock()
	defer m.mu.Unlock()
	key := from.IP.String()
	rw := m.rate[key]
	now := time.Now()
	if rw == nil || now.Sub(rw.start) > time.Second {
		if len(m.rate) > 512 {
			m.rate = map[string]*rateWindow{}
		}
		rw = &rateWindow{start: now}
		m.rate[key] = rw
	}
	rw.n++
	if rw.n > 20 {
		return
	}
	var bc mpBeacon
	if json.Unmarshal(b, &bc) != nil || bc.M != mpMagic || bc.V != mpProtocol {
		return
	}
	if bc.ID == m.selfID || len(bc.ID) == 0 || len(bc.ID) > 32 || bc.Port < 1 || bc.Port > 65535 || bc.Max < 0 || bc.Max > 16 || bc.Players < 0 || bc.Players > 16 {
		return
	}
	if bc.TitleID != "" && (len(bc.TitleID) > 16 || strings.Trim(strings.ToUpper(bc.TitleID), "0123456789ABCDEF") != "") {
		return
	}
	id := bc.ID + "@" + key
	if _, known := m.found[id]; !known && len(m.found) >= mpMaxSessions {
		return
	}
	s := MPSession{ID: id, Name: cleanLabel(bc.Name, 60), Host: cleanLabel(bc.Host, 32), Title: cleanLabel(bc.Title, 100), TitleID: strings.ToUpper(bc.TitleID),
		Version: cleanLabel(bc.Version, 32), Players: bc.Players, Max: bc.Max, Locked: bc.Locked, Address: key, Port: bc.Port, Nexus: cleanLabel(bc.Nexus, 16), LatencyMs: -1}
	if old := m.found[id]; old != nil {
		s.LatencyMs = old.s.LatencyMs
	}
	m.found[id] = &foundSession{s: s, seen: now}
	for k, f := range m.found { // forget what stopped announcing
		if now.Sub(f.seen) > mpBeaconTTL*3 {
			delete(m.found, k)
		}
	}
}

// ---------- latency

// Ping measures the round trip to a host that answers the echo on the beacon port.
func Ping(addr string, port int, timeout time.Duration) (int, error) {
	c, err := net.Dial("udp4", net.JoinHostPort(addr, itoa(port)))
	if err != nil {
		return -1, err
	}
	defer c.Close()
	var nb [6]byte
	_, _ = rand.Read(nb[:])
	nonce := hex.EncodeToString(nb[:])
	start := time.Now()
	if _, err := c.Write([]byte("NXMP-PING " + nonce)); err != nil {
		return -1, err
	}
	_ = c.SetReadDeadline(time.Now().Add(timeout))
	buf := make([]byte, 64)
	n, err := c.Read(buf)
	if err != nil || string(buf[:n]) != "NXMP-PONG "+nonce {
		return -1, errors.New("no answer")
	}
	return int(time.Since(start).Milliseconds()), nil
}

// ServeEcho answers pings while hosting (started with the beacons' socket on the beacon port).
func (m *Multiplayer) serveEcho() (stop func(), err error) {
	c, err := net.ListenUDP("udp4", &net.UDPAddr{Port: m.beaconPort + 1})
	if err != nil {
		return func() {}, err
	}
	go func() {
		buf := make([]byte, 64)
		for {
			n, from, err := c.ReadFromUDP(buf)
			if err != nil {
				return
			}
			if n > 10 && n < 40 && strings.HasPrefix(string(buf[:n]), "NXMP-PING ") {
				_, _ = c.WriteToUDP([]byte("NXMP-PONG "+string(buf[10:n])), from)
			}
		}
	}()
	return func() { c.Close() }, nil
}

// MeasureLatency pings a discovered session and stores the result.
func (m *Multiplayer) MeasureLatency(id string) (int, error) {
	m.mu.Lock()
	f := m.found[id]
	port := m.beaconPort
	m.mu.Unlock()
	if f == nil {
		return -1, errors.New("That session is no longer there.")
	}
	ms, err := Ping(f.s.Address, port+1, 800*time.Millisecond)
	m.mu.Lock()
	if g := m.found[id]; g != nil {
		g.s.LatencyMs = ms
	}
	m.mu.Unlock()
	return ms, err
}

// ---------- STUN (opt-in: a third-party server sees this PC's address)

// STUNLookup asks a STUN server for this PC's public address (RFC 5389 binding request).
func STUNLookup(server string, timeout time.Duration) (string, error) {
	if err := validHostPort(server); err != nil {
		return "", err
	}
	c, err := net.Dial("udp4", server)
	if err != nil {
		return "", err
	}
	defer c.Close()
	req := make([]byte, 20)
	binary.BigEndian.PutUint16(req[0:], 0x0001)
	binary.BigEndian.PutUint32(req[4:], 0x2112A442)
	tid := req[8:20]
	_, _ = rand.Read(tid)
	if _, err := c.Write(req); err != nil {
		return "", err
	}
	_ = c.SetReadDeadline(time.Now().Add(timeout))
	buf := make([]byte, 548)
	n, err := c.Read(buf)
	if err != nil {
		return "", errors.New("The STUN server did not answer.")
	}
	return parseSTUN(buf[:n], tid)
}

func parseSTUN(b, tid []byte) (string, error) {
	if len(b) < 20 || binary.BigEndian.Uint16(b[0:]) != 0x0101 || binary.BigEndian.Uint32(b[4:]) != 0x2112A442 || string(b[8:20]) != string(tid) {
		return "", errors.New("The STUN answer was not valid.")
	}
	l := int(binary.BigEndian.Uint16(b[2:]))
	if l > len(b)-20 {
		return "", errors.New("The STUN answer was cut short.")
	}
	body := b[20 : 20+l]
	for len(body) >= 4 {
		t, al := binary.BigEndian.Uint16(body[0:]), int(binary.BigEndian.Uint16(body[2:]))
		if 4+al > len(body) {
			break
		}
		v := body[4 : 4+al]
		if t == 0x0020 && al >= 8 && v[1] == 0x01 { // XOR-MAPPED-ADDRESS, IPv4
			port := binary.BigEndian.Uint16(v[2:]) ^ 0x2112
			ip := net.IPv4(v[4]^0x21, v[5]^0x12, v[6]^0xA4, v[7]^0x42)
			return net.JoinHostPort(ip.String(), itoa(int(port))), nil
		}
		adv := 4 + al
		if adv%4 != 0 {
			adv += 4 - adv%4
		}
		if adv >= len(body) {
			break
		}
		body = body[adv:]
	}
	return "", errors.New("The STUN answer had no address.")
}

// LookupPublic runs the STUN lookup, only when the person allowed it in the settings.
func (m *Multiplayer) LookupPublic() (string, error) {
	m.mu.Lock()
	ok, srv := m.settings.STUN, m.settings.STUNServer
	m.mu.Unlock()
	if !ok {
		return "", errors.New("The public-address lookup is off. Turn it on in the multiplayer settings if you accept that the STUN server sees this PC's address.")
	}
	a, err := STUNLookup(srv, 3*time.Second)
	if err != nil {
		return "", err
	}
	host, _, _ := net.SplitHostPort(a)
	m.mu.Lock()
	m.public = host
	m.mu.Unlock()
	return host, nil
}
