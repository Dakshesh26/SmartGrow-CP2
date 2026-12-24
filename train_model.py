import numpy as np
import pandas as pd
import matplotlib.pyplot as plt
import joblib

from sklearn.linear_model import LinearRegression
from sklearn.ensemble import RandomForestRegressor
from sklearn.metrics import mean_absolute_error, mean_squared_error, r2_score

# --- 1. LOAD & SORT DATA ---
FILE_PATH = "smartgrow_3weeks_dataset.csv"
HORIZON_ROWS = 36  # 36 rows ≈ 6 hours ahead (72 for 12h, 144 for 24h)

df = pd.read_csv(FILE_PATH)
df["DateTime"] = pd.to_datetime(df["DateTime"])
df = df.sort_values("DateTime").dropna().reset_index(drop=True)

# --- 2. FEATURE ENGINEERING & DELTA TARGET ---
if "HourOfDay" not in df.columns:
    df["HourOfDay"] = df["DateTime"].dt.hour

# Recent drying trend over the past ~1 hour (6 intervals)
df["Moisture_Change_1h"] = df["SoilMoisture"] - df["SoilMoisture"].shift(6)

# Target: 6-hour future moisture and the 6-hour change (delta)
df["Target_Moisture"] = df["SoilMoisture"].shift(-HORIZON_ROWS)
df["Target_Delta"] = df["Target_Moisture"] - df["SoilMoisture"]

# Exclude windows containing a pump trigger or the post-watering soaking period
pump_int = df["PumpActive"].astype(int)
pump_in_future = pump_int.rolling(window=HORIZON_ROWS + 1).max().shift(-HORIZON_ROWS)
pump_in_past_1h = pump_int.rolling(window=7, min_periods=1).max()

clean_df = df[
    (pump_in_future == 0) &
    (pump_in_past_1h == 0) &
    (df["Moisture_Change_1h"] <= 5) &
    (df["Target_Moisture"] <= df["SoilMoisture"] + 5)
].dropna().reset_index(drop=True)

print(f"Usable dry-down samples: {len(clean_df)}")

# --- 3. CHRONOLOGICAL 80/20 SPLIT ---
features = [
    "SoilMoisture",
    "Temperature",
    "Humidity",
    "LightLevel",
    "HourOfDay",
    "Moisture_Change_1h",
]
X = clean_df[features]
y_delta = clean_df["Target_Delta"]
y_abs = clean_df["Target_Moisture"]

split_idx = int(len(clean_df) * 0.8)
X_train, X_test = X.iloc[:split_idx], X.iloc[split_idx:]
y_delta_train, y_delta_test = y_delta.iloc[:split_idx], y_delta.iloc[split_idx:]
y_abs_test = y_abs.iloc[split_idx:]
test_dates = clean_df["DateTime"].iloc[split_idx:]
current_moisture_test = X_test["SoilMoisture"].values

# --- 4. TRAIN MODELS (ON DELTA) ---
# Naive baseline: assume 0 change (future moisture == current moisture)
naive_delta_preds = np.zeros_like(y_delta_test)
naive_abs_preds = current_moisture_test

lr = LinearRegression()
lr.fit(X_train, y_delta_train)
lr_delta_preds = lr.predict(X_test)
lr_abs_preds = current_moisture_test + lr_delta_preds

rf = RandomForestRegressor(n_estimators=150, max_depth=12, random_state=42)
rf.fit(X_train, y_delta_train)
rf_delta_preds = rf.predict(X_test)
rf_abs_preds = current_moisture_test + rf_delta_preds

# --- 5. EVALUATE ---
def print_metrics(name, y_true, y_pred):
    mae = mean_absolute_error(y_true, y_pred)
    rmse = np.sqrt(mean_squared_error(y_true, y_pred))
    r2 = r2_score(y_true, y_pred)
    print(f"{name:18s} | MAE: {mae:.2f}% | RMSE: {rmse:.2f}% | R2: {r2:.4f}")
    return mae

print("\n--- 6-Hour Forecast (Reconstructed Absolute Moisture) ---")
print_metrics("Naive Baseline", y_abs_test, naive_abs_preds)
lr_mae = print_metrics("Linear Regression", y_abs_test, lr_abs_preds)
rf_mae = print_metrics("Random Forest", y_abs_test, rf_abs_preds)

print("\n--- 6-Hour Moisture Change (Delta) ---")
print_metrics("Naive Baseline", y_delta_test, naive_delta_preds)
print_metrics("Linear Regression", y_delta_test, lr_delta_preds)
print_metrics("Random Forest", y_delta_test, rf_delta_preds)

# Plot 1: Actual vs Predicted (Test Set)
plt.figure(figsize=(10, 4))
plt.plot(test_dates, y_abs_test.values, label="Actual Moisture (6h ahead)", linewidth=2)
plt.plot(test_dates, rf_abs_preds, label="Random Forest (Delta) Predicted", linestyle="--")
plt.plot(test_dates, lr_abs_preds, label="Linear Regression (Delta) Predicted", linestyle=":")
plt.title("SmartGrow: Actual vs. Predicted Soil Moisture (6h Ahead, Delta Model)")
plt.xlabel("DateTime")
plt.ylabel("Soil Moisture (%)")
plt.legend()
plt.tight_layout()
plt.savefig("actual_vs_predicted.png", dpi=150)
plt.show()

# Plot 2: Feature Importance (Random Forest)
importances = pd.Series(rf.feature_importances_, index=features).sort_values()
plt.figure(figsize=(7, 4))
importances.plot(kind="barh")
plt.title("Feature Importance for 6-Hour Moisture Drop (Delta Model)")
plt.xlabel("Importance Score")
plt.tight_layout()
plt.savefig("feature_importance.png", dpi=150)
plt.show()

# --- 6. SAVE BEST MODEL ---
if rf_mae < lr_mae:
    best_model, best_name = rf, "Random Forest"
else:
    best_model, best_name = lr, "Linear Regression"

joblib.dump(best_model, "smartgrow_model.pkl")
print(f"\nSaved best model ({best_name}) to smartgrow_model.pkl")