import time
from datetime import datetime, timezone, timedelta
import joblib
import pandas as pd
import firebase_admin
from firebase_admin import credentials, db

# Firebase and local file paths
DATABASE_URL = "https://smartgrow-capstone-default-rtdb.asia-southeast1.firebasedatabase.app"
LOGS_PATH = "/SmartGrow/Plants/Plant_01/Logs"
PREDICTION_PATH = "/SmartGrow/Plants/Plant_01/Prediction"
MODEL_PATH = "smartgrow_model.pkl"
KEY_PATH = "serviceAccountKey.json"

# Load trained Random Forest delta model and connect to Firebase RTDB
model = joblib.load(MODEL_PATH)

if not firebase_admin._apps:
    cred = credentials.Certificate(KEY_PATH)
    firebase_admin.initialize_app(cred, {"databaseURL": DATABASE_URL})

logs_ref = db.reference(LOGS_PATH)
pred_ref = db.reference(PREDICTION_PATH)
MYT = timezone(timedelta(hours=8))  # Malaysia time (UTC+8)


def get_latest_valid(records, key):
    # Walk backwards to grab the newest valid value in case a sensor read was skipped
    for rec in reversed(records):
        val = rec.get(key)
        if val is not None:
            return float(val)
    return None


def run_prediction(entries):
    records = [v for v in entries.values() if isinstance(v, dict)]
    if not records:
        return

    records.sort(key=lambda r: r.get("Timestamp", 0))
    latest = records[-1]

    # Skip the mid-watering log and wait for the pump-off log ~3s later
    if latest.get("PumpActive") is True:
        return

    # Soil and light must come from the latest log; temp/humidity can fall back if DHT22 glitched
    soil_now = get_latest_valid([latest], "SoilMoisture")
    light_now = get_latest_valid([latest], "LightLevel")
    temp_now = get_latest_valid(records, "Temperature")
    hum_now = get_latest_valid(records, "Humidity")

    if None in (soil_now, temp_now, hum_now, light_now):
        print("Skipped prediction: missing sensor values in recent logs.")
        return

    ts_ms = latest.get("Timestamp")
    if ts_ms:
        dt_myt = datetime.fromtimestamp(ts_ms / 1000.0, tz=timezone.utc).astimezone(MYT)
        # Find the log closest to 1 hour ago so extra pump logs don't skew the drying rate
        target_1h_ago = ts_ms - (3600 * 1000)
        prev_records = [
            r for r in records[:-1]
            if r.get("Timestamp") and r.get("SoilMoisture") is not None
        ]
        older = min(prev_records, key=lambda r: abs(r["Timestamp"] - target_1h_ago)) if prev_records else latest
    else:
        dt_myt = datetime.now(MYT)
        older = records[0]

    moisture_change_1h = soil_now - float(older.get("SoilMoisture", soil_now))

    # Match the exact feature names and order used during training
    X = pd.DataFrame([{
        "SoilMoisture": soil_now,
        "Temperature": temp_now,
        "Humidity": hum_now,
        "LightLevel": light_now,
        "HourOfDay": dt_myt.hour,
        "Moisture_Change_1h": moisture_change_1h,
    }])

    # Model predicts the 6-hour change (delta); add it back to current moisture
    pred_delta = float(model.predict(X)[0])
    pred_6h = soil_now + pred_delta

    # Moisture shouldn't increase over 6h without watering, so cap at current reading
    pred_6h = min(pred_6h, soil_now)
    pred_6h = round(max(0.0, min(100.0, pred_6h)), 1)

    # Decide status and whether to arm the pump alert
    if soil_now <= 5.0:
        alert = False  # Keep pump off when probe is unplugged or reading air
        status = "Sensor Disconnected / Very Dry"
    elif soil_now <= 35.0:
        alert = True
        status = "Watering Needed Now"
    elif pred_6h <= 35.0:
        alert = True
        status = "Watering Needed Soon"
    else:
        alert = False
        status = "Optimal"

    payload = {
        "CurrentMoisture": round(soil_now, 1),
        "PredictedMoisture6h": pred_6h,
        "WateringAlert": alert,
        "Status": status,
        "UpdatedAt": datetime.now(MYT).strftime("%Y-%m-%d %H:%M:%S"),
    }

    pred_ref.set(payload)
    print(
        f"[{payload['UpdatedAt']}] "
        f"Now: {soil_now:.1f}% | 6h Forecast: {pred_6h:.1f}% ({pred_delta:+.1f}%) | {payload['Status']}"
    )


# Main loop: poll Firebase every 10s and predict whenever a new log comes in
print(f"SmartGrow ML worker started. Watching {LOGS_PATH}...")
last_seen_state = None
warned_empty = False

while True:
    try:
        # Pull last 15 logs to guarantee at least 1 hour of history even after pump events
        recent = logs_ref.order_by_key().limit_to_last(15).get()
        if isinstance(recent, dict) and recent:
            warned_empty = False
            newest_key = sorted(recent.keys())[-1]
            current_state = (newest_key, recent[newest_key])
            if current_state != last_seen_state:
                run_prediction(recent)
                last_seen_state = current_state
        elif not warned_empty:
            print(f"No logs found yet at {LOGS_PATH}. Waiting for ESP32 data...")
            warned_empty = True
    except Exception as e:
        print(f"Error: {e}")

    time.sleep(10)