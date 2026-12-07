import importlib.util
from contextlib import closing
import sqlite3
import sys
import time
import uuid
from pathlib import Path

import pytest
from fastapi.testclient import TestClient


# Fixture โหลด main.py ของฝั่ง cloud แบบแยก module ต่อเทสต์และสร้าง TestClient พร้อม DB ชั่วคราว
@pytest.fixture
def api(tmp_path, monkeypatch):
    monkeypatch.setenv("VSM_DB", str(tmp_path / "test.db"))
    monkeypatch.setenv("VSM_ENV", "production")
    monkeypatch.setenv("VSM_CORS_ORIGINS", "https://dashboard.example.test")
    backend_path = Path(__file__).resolve().parents[1] / "main.py"
    module_name = f"cloud_main_test_{uuid.uuid4().hex}"
    spec = importlib.util.spec_from_file_location(module_name, backend_path)
    backend = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = backend
    try:
        spec.loader.exec_module(backend)
        with TestClient(backend.app) as client:
            yield backend, client
    finally:
        sys.modules.pop(module_name, None)


# สร้างผู้ใช้ทดสอบเริ่มต้น (alice) ในฐานข้อมูลของ backend
def create_user(backend):
    backend.add_user("alice", "correct-horse")


# ยิงคำขอ /login เพื่อขอ token ตามประเภท client ("gateway" หรือ "viewer")
def login(client, kind="gateway"):
    return client.post(
        "/login",
        json={"username": "alice", "password": "correct-horse", "client": kind},
    )


# ทดสอบการเข้าสู่ระบบ /login ทั้งกรณีรหัสผ่านถูก (ได้ token) และรหัสผ่านผิด
def test_login_success_and_failure(api):
    backend, client = api
    create_user(backend)

    success = login(client)
    assert success.status_code == 200
    assert success.json()["success"] is True
    assert success.json()["userID"] == 1
    assert success.json()["token"]

    failure = client.post(
        "/login",
        json={"username": "alice", "password": "wrong", "client": "gateway"},
    )
    assert failure.status_code == 200
    assert failure.json() == {"success": False}


# ทดสอบว่า gateway token ใช้ได้ครั้งเดียว และถูกเผา/ยกเลิกหลังอัปโหลดข้อมูลสำเร็จ
def test_gateway_token_is_consumed_after_upload(api):
    backend, client = api
    create_user(backend)
    credentials = login(client).json()
    payload = {
        "userID": credentials["userID"],
        "token": credentials["token"],
        "measurements": [{"hr": 72, "spo2": 98}],
    }

    assert client.post("/measurements", json=payload).status_code == 200
    assert client.post("/measurements", json=payload).status_code == 401


# ทดสอบว่าหากส่ง userID ไม่ตรงกับ token จะถูกปฏิเสธ (401) โดยยังไม่เผา token ทิ้ง
def test_wrong_user_id_is_rejected_without_consuming_token(api):
    backend, client = api
    create_user(backend)
    credentials = login(client).json()
    payload = {
        "userID": credentials["userID"] + 1,
        "token": credentials["token"],
        "measurements": [],
    }

    assert client.post("/measurements", json=payload).status_code == 401
    payload["userID"] = credentials["userID"]
    assert client.post("/measurements", json=payload).status_code == 200


# ทดสอบว่า viewer token สามารถนำมาเรียกดู /measurements ซ้ำได้หลายครั้งภายในอายุ token
def test_viewer_token_can_be_reused(api):
    backend, client = api
    create_user(backend)
    credentials = login(client, kind="viewer").json()
    headers = {"Authorization": f"Bearer {credentials['token']}"}

    first = client.get(
        "/measurements", params={"userID": credentials["userID"]}, headers=headers
    )
    second = client.get(
        "/measurements", params={"userID": credentials["userID"]}, headers=headers
    )

    assert first.status_code == second.status_code == 200
    assert first.json()["measurements"] == second.json()["measurements"] == []


# ทดสอบว่า token ที่หมดอายุ (เกิน TOKEN_TTL) จะถูกปฏิเสธด้วยสถานะ 401
def test_expired_token_is_rejected(api):
    backend, client = api
    create_user(backend)
    credentials = login(client, kind="viewer").json()
    expired_at = time.time() - backend.TOKEN_TTL - 1
    with closing(sqlite3.connect(backend.DB)) as connection, connection:
        connection.execute(
            "UPDATE tokens SET created_at=? WHERE token=?",
            (expired_at, credentials["token"]),
        )

    response = client.get(
        "/measurements",
        params={"userID": credentials["userID"]},
        headers={"Authorization": f"Bearer {credentials['token']}"},
    )

    assert response.status_code == 401


# ทดสอบการป้องกันข้อมูลซ้ำเมื่อส่ง session_id เดิมซ้ำ และตรวจว่าเก็บใน DB เพียง 1 ชุด
def test_duplicate_session_id_is_deduplicated(api):
    backend, client = api
    create_user(backend)

    first_creds = login(client).json()
    first = client.post(
        "/measurements",
        json={
            "userID": first_creds["userID"],
            "token": first_creds["token"],
            "session_id": "sess-abc-123",
            "measurements": [{"node_id": "node-1", "hr": 72, "spo2": 98}],
        },
    )
    assert first.status_code == 200
    assert first.json()["success"] is True
    assert first.json()["ai_decision"]["action"] == "normal"

    second_creds = login(client).json()
    second = client.post(
        "/measurements",
        json={
            "userID": second_creds["userID"],
            "token": second_creds["token"],
            "session_id": "sess-abc-123",
            "measurements": [{"node_id": "node-1", "hr": 72, "spo2": 98}],
        },
    )
    assert second.status_code == 200
    assert second.json() == {"success": True, "duplicate": True}

    viewer = login(client, kind="viewer").json()
    fetched = client.get(
        "/measurements",
        params={"userID": viewer["userID"]},
        headers={"Authorization": f"Bearer {viewer['token']}"},
    )
    assert fetched.status_code == 200
    assert len(fetched.json()["measurements"]) == 1


# ทดสอบว่า endpoint /analyze บังคับต้องมี viewer token ที่ถูกต้อง (ไม่มี token ได้ 401)
def test_analyze_requires_viewer_token(api):
    backend, client = api
    create_user(backend)
    response = client.post("/analyze", json={"userID": 1})
    assert response.status_code == 401


# ทดสอบการวิเคราะห์แบบ rule-based fallback และการกรองข้อมูลตาม node_id ใน /analyze
def test_analyze_rule_based_fallback_and_node_filter(api, monkeypatch):
    backend, client = api
    create_user(backend)
    monkeypatch.delenv("GEMINI_API_KEY", raising=False)

    gw = login(client, kind="gateway").json()
    client.post(
        "/measurements",
        json={
            "userID": gw["userID"],
            "token": gw["token"],
            "measurements": [
                {"node_id": "node-1", "hr": 72, "spo2": 98, "body_temp": 36.6, "t": 100},
                {"node_id": "node-2", "hr": 105, "spo2": 93, "body_temp": 37.9, "t": 110},
                {"node_id": "node-2", "hr": 112, "spo2": 92, "body_temp": 38.2, "t": 120},
            ],
        },
    )

    viewer = login(client, kind="viewer").json()
    headers = {"Authorization": f"Bearer {viewer['token']}"}

    node1 = client.post(
        "/analyze",
        json={"userID": viewer["userID"], "node_id": "node-1"},
        headers=headers,
    )
    assert node1.status_code == 200
    data1 = node1.json()
    assert data1["success"] is True
    assert data1["source"] == "rule-based"
    assert data1["risk_level"] == "low"
    assert data1["sample_count"] == 1

    node2 = client.post(
        "/analyze",
        json={"userID": viewer["userID"], "node_id": "node-2"},
        headers=headers,
    )
    assert node2.status_code == 200
    data2 = node2.json()
    assert data2["source"] == "rule-based"
    assert data2["risk_level"] == "high"
    assert data2["risk_score"] >= 5
    assert data2["sample_count"] == 2


# ทดสอบว่า /analyze เรียกใช้ summarize_with_gemini และคืน source="gemini" เมื่อตั้งค่า Gemini ไว้
def test_analyze_uses_gemini_when_configured(api, monkeypatch):
    backend, client = api
    create_user(backend)

    gw = login(client, kind="gateway").json()
    client.post(
        "/measurements",
        json={
            "userID": gw["userID"],
            "token": gw["token"],
            "measurements": [{"node_id": "node-1", "hr": 74, "spo2": 98, "body_temp": 36.7, "t": 100}],
        },
    )

    monkeypatch.setattr(
        backend,
        "summarize_with_gemini",
        lambda analysis, node_id=None: "สรุปจาก Gemini: สัญญาณชีพปกติทั้งหมด",
    )
    viewer = login(client, kind="viewer").json()
    response = client.post(
        "/analyze",
        json={"userID": viewer["userID"], "node_id": "node-1"},
        headers={"Authorization": f"Bearer {viewer['token']}"},
    )
    assert response.status_code == 200
    body = response.json()
    assert body["source"] == "gemini"
    assert body["summary"] == "สรุปจาก Gemini: สัญญาณชีพปกติทั้งหมด"


# ทดสอบลำดับความสำคัญของ env var สำหรับ API key (GOOGLE_API_KEY สำคัญกว่า GEMINI_API_KEY)
def test_google_api_key_env_var_precedence(api, monkeypatch):
    backend, _ = api
    monkeypatch.delenv("GOOGLE_API_KEY", raising=False)
    monkeypatch.delenv("GEMINI_API_KEY", raising=False)
    assert backend._get_google_api_key() == ""

    monkeypatch.setenv("GEMINI_API_KEY", "gemini-only-key")
    assert backend._get_google_api_key() == "gemini-only-key"

    monkeypatch.setenv("GOOGLE_API_KEY", "google-primary-key")
    assert backend._get_google_api_key() == "google-primary-key"


# ทดสอบว่า /analyze/chat ต้องยืนยันตัวตน (401) และปฏิเสธข้อความว่าง/ช่องว่างล้วน (400)
def test_analyze_chat_requires_auth_and_non_empty_message(api):
    backend, client = api
    create_user(backend)

    unauth = client.post("/analyze/chat", json={"userID": 1, "message": "ชีพจรปกติไหม"})
    assert unauth.status_code == 401

    viewer = login(client, kind="viewer").json()
    empty = client.post(
        "/analyze/chat",
        json={"userID": viewer["userID"], "message": "   "},
        headers={"Authorization": f"Bearer {viewer['token']}"},
    )
    assert empty.status_code == 400


# ทดสอบการถาม-ตอบใน /analyze/chat ทั้งแบบ rule-based fallback และแบบส่ง history ให้ Gemini
def test_analyze_chat_fallback_and_gemini_follow_up(api, monkeypatch):
    backend, client = api
    create_user(backend)
    monkeypatch.delenv("GOOGLE_API_KEY", raising=False)
    monkeypatch.delenv("GEMINI_API_KEY", raising=False)

    gw = login(client, kind="gateway").json()
    client.post(
        "/measurements",
        json={
            "userID": gw["userID"],
            "token": gw["token"],
            "measurements": [
                {"node_id": "node-1", "hr": 72, "spo2": 98, "body_temp": 36.6, "t": 100},
            ],
        },
    )

    viewer = login(client, kind="viewer").json()
    headers = {"Authorization": f"Bearer {viewer['token']}"}

    fallback = client.post(
        "/analyze/chat",
        json={"userID": viewer["userID"], "node_id": "node-1", "message": "ชีพจรตอนนี้ปกติไหม?"},
        headers=headers,
    )
    assert fallback.status_code == 200
    fb_body = fallback.json()
    assert fb_body["success"] is True
    assert fb_body["source"] == "rule-based"
    assert "72 bpm" in fb_body["reply"]
    assert fb_body["disclaimer"]

    seen = {}

    # ดักจับพารามิเตอร์ที่ส่งให้ answer_health_question_with_gemini แล้วคืนคำตอบจำลอง
    def fake_answer(question, analysis, recent_readings, history, node_id=None):
        seen["question"] = question
        seen["history_len"] = len(history)
        seen["sample_count"] = analysis["sample_count"]
        return "ชีพจร 72 bpm อยู่ในเกณฑ์พักผ่อนปกติ แนะนำให้ดื่มน้ำและพักผ่อนให้เพียงพอครับ"

    monkeypatch.setattr(backend, "answer_health_question_with_gemini", fake_answer)
    gemini_resp = client.post(
        "/analyze/chat",
        json={
            "userID": viewer["userID"],
            "node_id": "node-1",
            "message": "แล้วควรออกกำลังกายเบาๆ ได้ไหม?",
            "history": [
                {"role": "user", "text": "ชีพจรตอนนี้ปกติไหม?"},
                {"role": "model", "text": "ชีพจรล่าสุด 72 bpm ปกติ"},
            ],
        },
        headers=headers,
    )
    assert gemini_resp.status_code == 200
    g_body = gemini_resp.json()
    assert g_body["source"] == "gemini"
    assert "72 bpm" in g_body["reply"]
    assert seen == {
        "question": "แล้วควรออกกำลังกายเบาๆ ได้ไหม?",
        "history_len": 2,
        "sample_count": 1,
    }


# ทดสอบ rate limit ของ endpoint AI (/analyze และ /analyze/chat) เมื่อเรียกเกินกำหนดจะได้ 429 + Retry-After
def test_ai_endpoints_are_rate_limited(api, monkeypatch):
    backend, client = api
    create_user(backend)
    monkeypatch.setattr(backend, "AI_RATE_LIMIT", 2)
    monkeypatch.delenv("GOOGLE_API_KEY", raising=False)
    monkeypatch.delenv("GEMINI_API_KEY", raising=False)

    viewer = login(client, kind="viewer").json()
    headers = {"Authorization": f"Bearer {viewer['token']}"}

    assert client.post("/analyze", json={"userID": viewer["userID"]}, headers=headers).status_code == 200
    assert client.post(
        "/analyze/chat",
        json={"userID": viewer["userID"], "message": "สวัสดี"},
        headers=headers,
    ).status_code == 200

    limited = client.post(
        "/analyze/chat",
        json={"userID": viewer["userID"], "message": "ถามซ้ำ"},
        headers=headers,
    )
    assert limited.status_code == 429
    assert "Retry-After" in limited.headers


# ทดสอบโหมด production ว่า /config คืน testing=False และจำกัด CORS เฉพาะ origin ที่อนุญาต
def test_env_production_default_has_strict_cors(api):
    _, client = api
    cfg = client.get("/config")
    assert cfg.status_code == 200
    assert cfg.json() == {"env": "production", "testing": False}

    disallowed = client.options(
        "/login",
        headers={
            "Origin": "http://unlisted.example.test",
            "Access-Control-Request-Method": "POST",
        },
    )
    assert "access-control-allow-origin" not in disallowed.headers

    allowed = client.options(
        "/login",
        headers={
            "Origin": "https://dashboard.example.test",
            "Access-Control-Request-Method": "POST",
        },
    )
    assert allowed.headers.get("access-control-allow-origin") == "https://dashboard.example.test"


# ทดสอบโหมด testing ว่า /config คืน testing=True และเปิด CORS แบบ wildcard (*) ได้
def test_env_testing_relaxes_cors_and_exposes_testing_config(tmp_path, monkeypatch):
    monkeypatch.setenv("VSM_DB", str(tmp_path / "test_env.db"))
    monkeypatch.setenv("VSM_ENV", "testing")
    monkeypatch.setenv("VSM_CORS_ORIGINS", "")

    backend_path = Path(__file__).resolve().parents[1] / "main.py"
    module_name = f"cloud_main_testing_{uuid.uuid4().hex}"
    spec = importlib.util.spec_from_file_location(module_name, backend_path)
    backend = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = backend
    try:
        spec.loader.exec_module(backend)
        with TestClient(backend.app) as client:
            cfg = client.get("/config")
            assert cfg.status_code == 200
            assert cfg.json() == {"env": "testing", "testing": True}

            preflight = client.options(
                "/login",
                headers={
                    "Origin": "http://localhost:8080",
                    "Access-Control-Request-Method": "POST",
                },
            )
            assert preflight.status_code == 200
            assert preflight.headers.get("access-control-allow-origin") == "*"
    finally:
        sys.modules.pop(module_name, None)


# ทดสอบว่า POST /measurements คืนผล ai_decision (action="alert", risk_level="high") เมื่อค่าผิดปกติรุนแรง
def test_post_measurements_returns_closed_loop_ai_decision(api, monkeypatch):
    backend, client = api
    create_user(backend)
    monkeypatch.setenv("GOOGLE_API_KEY", "test-key")
    monkeypatch.setattr(
        backend,
        "summarize_with_gemini",
        lambda analysis, node_id=None: "Gemini AI: ตรวจพบชีพจรสูงและ SpO2 ต่ำ แนะนำให้แจ้งเตือนทันที",
    )

    gw = login(client, kind="gateway").json()
    resp = client.post(
        "/measurements",
        json={
            "userID": gw["userID"],
            "token": gw["token"],
            "measurements": [
                {"node_id": "node-1", "hr": 132, "spo2": 89, "body_temp": 38.9, "t": 100},
            ],
        },
    )
    assert resp.status_code == 200
    decision = resp.json()["ai_decision"]
    assert decision["source"] == "gemini"
    assert decision["action"] == "alert"
    assert decision["risk_level"] == "high"
    assert "Gemini AI" in decision["summary"]
