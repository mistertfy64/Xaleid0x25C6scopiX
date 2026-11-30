# Gateway Node
## Context
The gateway node currently has a MQTT broker that accepts a payload. 
It reads the messages from the MQTT broker and sends it to a cloud service, to a dashboard.

## Target
From the current MQTT message format, make it match the following from the sensor node's code:
```c
snprintf(payload, sizeof payload,
           "{\"node_id\":\"%s\",\"seq\":%lu,\"hr\":%s,\"spo2\":%s,"
           "\"body_temp\":%s,\"amb_temp\":%s,\"bus_v\":%s,"
           "\"current_ma\":%s,\"power_mw\":%s,\"finger\":%s,\"uptime_ms\":%lu}",
           NODE_ID, (unsigned long)seq, hr, spo2, temp, amb, busV, curMa, pwrMw,
           (maxOk && finger) ? "true" : "false", now);
```
Right now, focus only on the gateway node (`gateway/`) directory, and do not do anything to the `cloud/` directory yet.
