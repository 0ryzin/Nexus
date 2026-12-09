// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel IPC checked against libnx's client code (tests/third_party/libnx, unmodified): every
// message below is built by libnx's sf/ headers and every reply is parsed by them, so the HIPC,
// CMIF, domain and TIPC layouts NEXUS implements are compared with an independent implementation.
// The kernel side runs in tests/test_ipc_harness.cpp.
#include <stdio.h>
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_read(u64 addr, void* dst, size_t n);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static Result get_service(TipcService* sm, const char* name, Handle* out) {
    u64 n = 0;
    memcpy(&n, name, strlen(name));
    // TIPC GetServiceHandle (sm: 12.0.0+), as libnx's smGetServiceOriginal but over TIPC
    return tipcDispatchIn(sm, 1, n, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = out);
}

int nx_ipc_tests(void) {
    // ---- sm: over TIPC and over CMIF ----
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    Handle h = INVALID_HANDLE;
    CHECK(get_service(&sm, "csrng", &h) != 0, "TIPC GetServiceHandle before RegisterClient is not served (NEXUS reports a gap)");
    Result rc = tipcDispatch(&sm, 0, .in_send_pid = true);
    CHECK(rc == 0, "TIPC sm: RegisterClient (rc 0x%x)", rc);
    rc = get_service(&sm, "nxtest", &h);
    CHECK(rc == 0 && h != INVALID_HANDLE, "TIPC sm: GetServiceHandle moves a handle (rc 0x%x)", rc);

    Service smc;
    serviceCreate(&smc, nx_connect_sm());
    u64 pid_placeholder = 0;
    rc = serviceDispatchIn(&smc, 0, pid_placeholder, .in_send_pid = true);
    CHECK(rc == 0, "CMIF sm: RegisterClient (rc 0x%x)", rc);
    u64 name = 0;
    memcpy(&name, "nxtest", 6);
    Handle h2 = INVALID_HANDLE;
    rc = serviceDispatchIn(&smc, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h2);
    CHECK(rc == 0 && h2 != INVALID_HANDLE, "CMIF sm: GetServiceHandle (libnx smGetServiceOriginal form) (rc 0x%x)", rc);

    // ---- TIPC with output data (any NEXUS service accepts TIPC framing) ----
    Handle h3 = INVALID_HANDLE;
    rc = get_service(&sm, "nxtest", &h3);
    TipcService tt;
    tipcCreate(&tt, h3);
    struct { u32 a, b; } tin = {1000, 337};
    u32 tsum = 0;
    if (rc == 0) rc = tipcDispatchInOut(&tt, 0, tin, tsum);
    CHECK(rc == 0 && tsum == 1337, "TIPC request with input and output (rc 0x%x, %u)", rc, tsum);
    tipcClose(&tt);

    // ---- plain session: arguments, B buffer, pointer buffer size, clone ----
    Service t;
    serviceCreate(&t, h);
    struct { u32 a, b; } in = {40, 2};
    u32 sum = 0;
    rc = serviceDispatchInOut(&t, 0, in, sum);
    CHECK(rc == 0 && sum == 42, "CMIF request with input and output (rc 0x%x, %u)", rc, sum);
    u16 pbs = 0;
    rc = cmifQueryPointerBufferSize(t.session, &pbs);
    CHECK(rc == 0 && pbs != 0, "control QueryPointerBufferSize (rc 0x%x, %u)", rc, pbs);
    const u64 buf = nx_buffer();
    u8 fill = 0x5A;
    rc = serviceDispatchIn(&t, 2, fill, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                           .buffers = { { (void*)(uintptr_t)buf, 48 } });
    u8 got[49] = {0};
    nx_read(buf, got, 49);
    CHECK(rc == 0 && got[0] == 0x5A && got[47] == 0x5A && got[48] == 0, "B (map alias, out) buffer written exactly (rc 0x%x)", rc);
    Service tc;
    rc = serviceClone(&t, &tc);
    sum = 0;
    if (rc == 0) rc = serviceDispatchInOut(&tc, 0, in, sum);
    CHECK(rc == 0 && sum == 42, "control CloneCurrentObject gives a working session (rc 0x%x)", rc);
    serviceClose(&tc);
    Service tx;
    rc = serviceCloneEx(&t, 7, &tx);
    CHECK(rc == 0 && tx.session != INVALID_HANDLE, "control CloneCurrentObjectEx (rc 0x%x)", rc);
    serviceClose(&tx);

    // ---- sub-objects of a plain session come back as moved session handles ----
    Service s0;
    u32 tag = 5;
    rc = serviceDispatchIn(&t, 1, tag, .out_num_objects = 1, .out_objects = &s0);
    u32 v = 0;
    if (rc == 0) rc = serviceDispatchOut(&s0, 0, v);
    CHECK(rc == 0 && v == 5 && !serviceIsDomain(&s0), "object output on a plain session is a new session (rc 0x%x, tag %u)", rc, v);
    serviceClose(&s0);

    // ---- domains ----
    rc = serviceConvertToDomain(&t);
    CHECK(rc == 0 && serviceIsDomain(&t) && t.object_id != 0, "control ConvertCurrentObjectToDomain (rc 0x%x, id %u)", rc, t.object_id);
    sum = 0;
    rc = serviceDispatchInOut(&t, 0, in, sum);
    CHECK(rc == 0 && sum == 42, "domain request to the root object (rc 0x%x, %u)", rc, sum);
    Service a, b;
    tag = 10;
    rc = serviceDispatchIn(&t, 1, tag, .out_num_objects = 1, .out_objects = &a);
    CHECK(rc == 0 && serviceIsDomainSubservice(&a) && a.object_id != t.object_id, "domain output object becomes an object id (rc 0x%x, id %u)", rc, a.object_id);
    tag = 32;
    rc = serviceDispatchIn(&t, 1, tag, .out_num_objects = 1, .out_objects = &b);
    CHECK(rc == 0 && b.object_id != a.object_id, "second domain object (rc 0x%x, id %u)", rc, b.object_id);
    v = 0;
    rc = serviceDispatchOut(&a, 0, v);
    CHECK(rc == 0 && v == 10, "domain request to a sub-object (rc 0x%x, %u)", rc, v);
    v = 0;
    rc = serviceDispatchOut(&a, 1, v, .in_num_objects = 1, .in_objects = { &b });
    CHECK(rc == 0 && v == 42, "domain input object (rc 0x%x, %u)", rc, v);
    Service bad;
    memset(&bad, 0, sizeof bad);
    rc = serviceDispatch(&a, 2, .out_num_objects = 1, .out_objects = &bad);
    CHECK(rc == 0x2A2, "failing domain command returns its result (rc 0x%x)", rc);
    Handle copied = INVALID_HANDLE;
    rc = cmifCopyFromCurrentDomain(t.session, b.object_id, &copied);
    Service bc;
    serviceCreate(&bc, copied);
    v = 0;
    if (rc == 0) rc = serviceDispatchOut(&bc, 0, v);
    CHECK(rc == 0 && v == 32, "control CopyFromCurrentDomain gives a session to that object (rc 0x%x, %u)", rc, v);
    serviceClose(&bc);
    serviceClose(&b); // domain Release
    v = 0;
    rc = serviceDispatchOut(&a, 0, v);
    CHECK(rc == 0 && v == 10, "other objects work after a domain Release (rc 0x%x)", rc);
    serviceClose(&a);
    serviceClose(&t); // session close
    serviceClose(&smc);
    tipcClose(&sm);

    printf("ipc vs libnx: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
