package com.stm32.health

import org.json.JSONObject

data class HealthData(
    val heartRate: Double?,
    val oxygen: Double?,
    val environmentTemperature: Double?,
    val humidity: Double?,
    val measurementValid: Boolean
)

object HealthDataParser {
    fun parse(line: String): HealthData {
        val json = JSONObject(line)
        val valid = json.optInt("valid", 1) == 1
        return HealthData(
            heartRate = if (valid) json.finiteDouble("hr") else null,
            oxygen = if (valid) json.finiteDouble("spo2") else null,
            environmentTemperature = json.finiteDouble("env_temp"),
            humidity = json.finiteDouble("humidity"),
            measurementValid = valid
        )
    }

    private fun JSONObject.finiteDouble(name: String): Double? {
        if (!has(name) || isNull(name)) return null
        val value = optDouble(name, Double.NaN)
        return value.takeIf { it.isFinite() }
    }
}
