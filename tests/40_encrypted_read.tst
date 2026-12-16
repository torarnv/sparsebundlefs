#!/usr/bin/env testrunner.sh

source "$(dirname "$0")/testhelpers.sh"

mount_options="-o password_file=$TEST_PASSWORD_FILE"

function setup() {
    test ! -z "$TEST_ENCRYPTED_BUNDLE"
    read -r mount_dir dmg_file < <(TEST_BUNDLE=$TEST_ENCRYPTED_BUNDLE mount_sparsebundle $mount_options)
}

function test_dmg_has_expected_size() {
    size=$(ls -dn $dmg_file | awk '{print $5; exit}')
    test $size -eq 1099511627776
}

function test_dmg_has_correct_number_of_blocks() {
    _test_dmg_has_correct_number_of_blocks
}

function test_dmg_contents_is_same_as_testdata() {
    _test_dmg_contents_is_same_as_testdata
}

function test_wrong_password_is_rejected() {
    local password_file=$(mktemp)
    local wrong_mount_dir=$(mktemp -d)
    echo "not the password" > $password_file
    local output status=0
    output=$(sparsebundlefs -o password_file=$password_file $TEST_ENCRYPTED_BUNDLE $wrong_mount_dir 2>&1) || status=$?
    rm -f $password_file && rmdir $wrong_mount_dir
    test $status -ne 0 && [[ "$output" == *"incorrect password"* ]]
}

function teardown() {
    umount $mount_dir && rm -Rf $mount_dir
}
