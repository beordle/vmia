// What go.build compiles: a program that pulls in fmt, net/http and encoding/json, so that the
// build compiles a good part of the standard library (the build cache starts empty).
package main

import (
	"encoding/json"
	"fmt"
	"net/http"
)

func main() {
	b, _ := json.Marshal(map[string]int{"status": http.StatusOK})
	fmt.Println(string(b))
}
