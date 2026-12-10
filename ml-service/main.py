from fastapi import FastAPI
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel
from typing import List
import numpy as np
from sklearn.ensemble import IsolationForest
from sklearn.linear_model import LinearRegression

app = FastAPI(title="ORTHOSYNC PRO ML Engine")

app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],
    allow_methods=["*"],
    allow_headers=["*"],
)

class SessionPoint(BaseModel):
    day_index: int
    peak_wrist_up: float
    peak_wrist_down: float
    peak_knuckle_1: float
    peak_knuckle_2: float
    peak_palm_force: float
    peak_knuckle_force: float
    alert_count: int = 0

class AnalysisRequest(BaseModel):
    sessions: List[SessionPoint]
    target_wrist_deg: float = 60.0

@app.get("/health")
def health_check():
    return {"status": "ONLINE", "engine": "IsolationForest + LinearRegression"}

@app.post("/predict")
def analyze_rehab(req: AnalysisRequest):
    data = req.sessions
    if not data:
        return {"recovery_score": 0, "risk_flag": "NO_DATA", "predicted_days_to_target": None, "anomalous_session_days": []}

    X = np.array([
        [s.peak_wrist_up, s.peak_wrist_down, s.peak_knuckle_1, s.peak_knuckle_2, s.peak_palm_force, s.peak_knuckle_force]
        for s in data
    ])

    anomalies = []
    if len(X) >= 4:
        clf = IsolationForest(contamination=0.15, random_state=42)
        preds = clf.fit_predict(X)
        anomalies = [data[i].day_index for i, p in enumerate(preds) if p == -1]

    days = np.array([s.day_index for s in data]).reshape(-1, 1)
    wrist_rom = np.array([s.peak_wrist_up for s in data])

    slope = 0.0
    predicted_days = None
    if len(data) >= 2:
        reg = LinearRegression().fit(days, wrist_rom)
        slope = float(reg.coef_[0])
        if slope > 0.2:
            remaining = max(0.0, req.target_wrist_deg - wrist_rom[-1])
            predicted_days = int(np.ceil(remaining / slope))

    latest = data[-1]
    rom_pct = min(60.0, (latest.peak_wrist_up / req.target_wrist_deg) * 60.0)
    grip_pct = min(25.0, (latest.peak_palm_force / 20.0) * 25.0)
    safety_pct = max(0.0, 15.0 - (latest.alert_count * 3.0))
    recovery_score = round(rom_pct + grip_pct + safety_pct, 1)

    if latest.alert_count >= 4:
        risk_flag = "OVERSTRAIN_RISK"
    elif len(data) >= 3 and slope < 0.5:
        risk_flag = "STIFFNESS_RISK"
    elif len(anomalies) > 0 and anomalies[-1] == latest.day_index:
        risk_flag = "ERRATIC_MOVEMENT"
    else:
        risk_flag = "SMOOTH_RECOVERY"

    return {
        "recovery_score": recovery_score,
        "risk_flag": risk_flag,
        "daily_rom_gain_deg": round(slope, 2),
        "predicted_days_to_target": predicted_days,
        "anomalous_session_days": anomalies,
    }
