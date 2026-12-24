import json
import pandas as pd

with open("smartgrow_3weeks_logs.json", "r") as f:
    raw_data = json.load(f)

if "Logs" in raw_data:
    raw_data = raw_data["Logs"]

df = pd.DataFrame.from_dict(raw_data, orient="index").reset_index(drop=True)

# Convert 13-digit ms Unix timestamp to UTC+8
df["DateTime"] = (
    pd.to_datetime(df["Timestamp"], unit="ms", utc=True)
    .dt.tz_convert("Asia/Kuala_Lumpur")
    .dt.tz_localize(None)
)

df = df.sort_values("DateTime").dropna().reset_index(drop=True)
df["HourOfDay"] = df["DateTime"].dt.hour

cols = ["DateTime", "HourOfDay", "SoilMoisture", "Temperature", "Humidity", "LightLevel", "PumpActive"]
df = df[cols]
df.to_csv("smartgrow_3weeks_dataset.csv", index=False)

# Quick dataset health check
print(f"Total rows: {len(df)}")
print(f"Date range: {df['DateTime'].min()}  -->  {df['DateTime'].max()}")
print(f"SoilMoisture range: {df['SoilMoisture'].min()}% to {df['SoilMoisture'].max()}%")
print(f"PumpActive == True count: {int(df['PumpActive'].sum())}")