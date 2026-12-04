int fixture_next(void) {
    static int value = 40;
    return ++value;
}
