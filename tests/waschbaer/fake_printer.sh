#!/bin/bash
# Fake Bambu printer: echoes project_file commands with success, logs all requests.
M="-h 127.0.0.1 -p 8883 -u bblp -P 12345678 --cafile ${WB_CA:?set WB_CA} --insecure"
mosquitto_sub $M -t device/SN123/request | while IFS= read -r line; do
  echo "$line" >> ${WB_LOG:-/tmp/waschbaer_itest/requests.log}
  if [[ "$line" == *project_file* ]]; then
    seq=$(echo "$line" | sed -E 's/.*"sequence_id":"([0-9]+)".*/\1/')
    if [[ "$line" == *reject_me* ]]; then
      # Like the H2C: upper-case FAIL with a reason
      mosquitto_pub $M -t device/SN123/report -m "{\"print\":{\"command\":\"project_file\",\"sequence_id\":\"$seq\",\"result\":\"FAIL\",\"reason\":\"ERROR STATE\",\"err_code\":0}}"
    else
      mosquitto_pub $M -t device/SN123/report -m "{\"print\":{\"command\":\"project_file\",\"sequence_id\":\"$seq\",\"result\":\"success\"}}"
    fi
  fi
  if [[ "$line" == *pushall* ]]; then
    mosquitto_pub $M -t device/SN123/report -m '{"print":{"command":"push_status","nozzle_temper":25.0,"gcode_state":"IDLE"}}'
  fi
done
