package main

import (
	"regexp"
	"strconv"
	"sync"
)

// The test engine's rooms: an in-memory network shared by every fakeEngine of the process, so two
// NEXUS instances in a test can host and join each other the way two PCs do. It follows the real
// room's rules (password, slots, names, errors) and carries no game traffic.
var fakeNet = struct {
	sync.Mutex
	rooms map[string]*fakeRoom // "host:port" and ":port" -> room
}{rooms: map[string]*fakeRoom{}}

type fakeRoom struct {
	req     RoomRequest
	members []RoomMember
	owner   *fakeEngine
}

type fakeRoomState struct {
	role, state, errCode string
	room                 *fakeRoom
	nick                 string
}

func fakeKey(addr string, port int) string {
	if addr == "" || addr == "127.0.0.1" || addr == "localhost" || addr == "0.0.0.0" {
		addr = "local"
	}
	return addr + ":" + strconv.Itoa(port)
}

func (f *fakeEngine) Room(req RoomRequest) int {
	fakeNet.Lock()
	defer fakeNet.Unlock()
	f.mu.Lock()
	defer f.mu.Unlock()
	rs := &f.room
	switch req.Action {
	case "leave", "close":
		f.fakeLeave()
		return 0
	case "host", "join":
	default:
		return -2
	}
	if rs.role != "" && rs.role != "none" {
		return -1
	}
	if req.Nickname == "" || len(req.Nickname) > 32 || len(req.Password) > 64 || req.Port < 1 || req.Port > 65535 {
		return -2
	}
	if req.Action == "host" {
		k := fakeKey(req.Bind, req.Port)
		if _, used := fakeNet.rooms[k]; used || req.Name == "" {
			rs.errCode = "cannot-host"
			return -3
		}
		max := req.MaxMembers
		if max < 2 || max > 16 {
			max = 8
		}
		req.MaxMembers = max
		room := &fakeRoom{req: req, owner: f}
		room.members = []RoomMember{{Nickname: req.Nickname}}
		fakeNet.rooms[k] = room
		rs.role, rs.state, rs.room, rs.nick, rs.errCode = "host", "joined", room, req.Nickname, ""
		return 0
	}
	rs.role, rs.nick, rs.errCode = "guest", req.Nickname, ""
	room := fakeNet.rooms[fakeKey(req.Address, req.Port)]
	switch {
	case room == nil:
		rs.state, rs.errCode = "idle", "no-answer"
	case room.req.Password != req.Password:
		rs.state, rs.errCode = "idle", "wrong-password"
	case len(room.members) >= room.req.MaxMembers:
		rs.state, rs.errCode = "idle", "room-full"
	case func() bool {
		// the engine's own rule (Room::IsValidNickname): 4-20 of [ a-zA-Z0-9._-], and not taken
		if !fakeNickRE.MatchString(req.Nickname) {
			return true
		}
		for _, m := range room.members {
			if m.Nickname == req.Nickname {
				return true
			}
		}
		return false
	}():
		rs.state, rs.errCode = "idle", "name-taken"
	default:
		room.members = append(room.members, RoomMember{Nickname: req.Nickname})
		rs.state, rs.room = "joined", room
	}
	return 0
}

// fakeLeave: caller holds fakeNet and f.mu
func (f *fakeEngine) fakeLeave() {
	rs := &f.room
	if rs.room != nil {
		if rs.role == "host" {
			for k, r := range fakeNet.rooms {
				if r == rs.room {
					delete(fakeNet.rooms, k)
				}
			}
		} else {
			kept := rs.room.members[:0]
			for _, m := range rs.room.members {
				if m.Nickname != rs.nick {
					kept = append(kept, m)
				}
			}
			rs.room.members = kept
		}
	}
	*rs = fakeRoomState{}
}

func (f *fakeEngine) RoomStatus() RoomStatus {
	fakeNet.Lock()
	defer fakeNet.Unlock()
	f.mu.Lock()
	defer f.mu.Unlock()
	rs := f.room
	st := RoomStatus{Role: rs.role, State: rs.state, Error: rs.errCode, Members: []RoomMember{}}
	if st.Role == "" {
		st.Role, st.State = "none", "idle"
	}
	if rs.room != nil && rs.state == "joined" {
		// a host closed the room under its guests
		still := false
		for _, r := range fakeNet.rooms {
			if r == rs.room {
				still = true
			}
		}
		if !still {
			return RoomStatus{Role: rs.role, State: "idle", Error: "lost-connection", Members: []RoomMember{}}
		}
		r := rs.room
		st.HasPassword = rs.role == "host" && r.req.Password != ""
		st.Room = &RoomInfo{Name: r.req.Name, Description: r.req.Description, Port: r.req.Port, Slots: r.req.MaxMembers}
		if r.req.Game != nil {
			st.Room.Game = *r.req.Game
		}
		st.Members = append(st.Members, r.members...)
	}
	return st
}

// fakeNickRE is the engine room's nickname rule.
var fakeNickRE = regexp.MustCompile(`^[ a-zA-Z0-9._-]{4,20}$`)
