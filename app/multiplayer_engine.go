package main

// The engine's network room (engine patch 0068, NEXUS 0.9.10): the part of NEXUS Multiplayer that
// carries a game's local-wireless and socket traffic between players' PCs. NEXUS's own session
// layer (multiplayer.go) decides who may join and how sessions are found; the engine's room
// does the connection and the carrying.

// RoomHost is an engine that can host or join a network room.
type RoomHost interface {
	// Room: 0 accepted, -1 a room is already active, -2 bad request, -3 the network or room could
	// not start, -4 this engine build has no rooms.
	Room(req RoomRequest) int
	RoomStatus() RoomStatus
}

// RoomRequest is nexus_engine_room's request.
type RoomRequest struct {
	Action      string        `json:"action"` // host | join | leave | close
	Name        string        `json:"name,omitempty"`
	Description string        `json:"description,omitempty"`
	Nickname    string        `json:"nickname,omitempty"`
	Address     string        `json:"address,omitempty"` // join
	Bind        string        `json:"bind,omitempty"`    // host: the interface address ("" = all)
	Port        int           `json:"port,omitempty"`
	Password    string        `json:"password,omitempty"`
	MaxMembers  int           `json:"maxMembers,omitempty"`
	Game        *RoomGameInfo `json:"game,omitempty"`
}

// RoomGameInfo is the game a room or a member is in.
type RoomGameInfo struct {
	Name    string `json:"name"`
	ID      string `json:"id"` // 16 hex digits
	Version string `json:"version"`
}

// RoomStatus is nexus_engine_room_status.
type RoomStatus struct {
	Role        string       `json:"role"`  // none | host | guest
	State       string       `json:"state"` // idle | joining | joined
	Error       string       `json:"error,omitempty"`
	HasPassword bool         `json:"hasPassword,omitempty"`
	Room        *RoomInfo    `json:"room,omitempty"`
	Members     []RoomMember `json:"members"`
}

// RoomInfo is the room as its members see it.
type RoomInfo struct {
	Name        string       `json:"name"`
	Description string       `json:"description"`
	Port        int          `json:"port"`
	Slots       int          `json:"slots"`
	Game        RoomGameInfo `json:"game"`
}

// RoomMember is one player in a room.
type RoomMember struct {
	Nickname string       `json:"nickname"`
	Game     RoomGameInfo `json:"game"`
	Address  string       `json:"address"` // the room's own address for the player (not an internet address)
}

// roomErrorText turns the engine's room error code into a sentence for the person.
func roomErrorText(code string) string {
	switch code {
	case "":
		return ""
	case "wrong-password":
		return "The password is wrong."
	case "room-full":
		return "The session is full."
	case "name-taken":
		return "Someone in the session already uses that name. Choose another name."
	case "address-taken":
		return "Another player already has the network address this player asked for."
	case "wrong-version":
		return "This NEXUS Engine and the host's are not the same version. Both players need the same NEXUS version."
	case "no-answer":
		return "The host did not answer. Check the address and port, that the host's session is open, and that its firewall or router lets UDP traffic to the session port through."
	case "kicked":
		return "The host removed you from the session."
	case "banned":
		return "The host has banned you from the session."
	case "lost-connection":
		return "The connection to the host was lost."
	case "cannot-host":
		return "The session could not be opened. The port may already be in use by another program."
	case "denied", "no-such-user":
		return "The host did not allow that."
	}
	return "The connection failed."
}
