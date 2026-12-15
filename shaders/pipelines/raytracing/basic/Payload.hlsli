// Copyright 2020 Google LLC

struct [raypayload] Payload {
    float3 hitValue : read(caller) : write(closesthit, miss);
};
