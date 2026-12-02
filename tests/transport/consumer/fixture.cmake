cmake_minimum_required(VERSION 4.4)

string(RANDOM LENGTH 16 run_id)
set(dir "${CMAKE_CURRENT_BINARY_DIR}/transport-fixture-${run_id}")
file(MAKE_DIRECTORY "${dir}")

function(generate)
  execute_process(COMMAND "${openssl}" ${ARGV} WORKING_DIRECTORY "${dir}"
    RESULT_VARIABLE status ERROR_VARIABLE log)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "TLS fixture generation failed: ${log}")
  endif()
endfunction()

foreach(ca IN ITEMS trusted other)
  generate(req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1
    -noenc -subj "/CN=${ca} fixture root" -days 1
    -keyout "${ca}.key" -out "${ca}.pem"
    -addext "basicConstraints=critical,CA:TRUE"
    -addext "keyUsage=critical,keyCertSign,cRLSign")
endforeach()
file(WRITE "${dir}/server.ext"
  "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=serverAuth\nsubjectAltName=DNS:service.test,IP:127.0.0.1\n")
file(WRITE "${dir}/client.ext"
  "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=clientAuth\nsubjectAltName=DNS:client.test\n")
foreach(peer IN ITEMS server client)
  generate(req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -noenc
    -subj "/CN=${peer} fixture leaf" -keyout "${peer}.key" -out "${peer}.req")
  generate(x509 -req -in "${peer}.req" -CA trusted.pem -CAkey trusted.key
    -CAcreateserial -out "${peer}.pem" -days 1 -extfile "${peer}.ext")
endforeach()

execute_process(COMMAND "${test}" "${dir}" RESULT_VARIABLE status)
file(REMOVE_RECURSE "${dir}")
if(NOT status EQUAL 0)
  message(FATAL_ERROR "Transport fixture exited with ${status}")
endif()
