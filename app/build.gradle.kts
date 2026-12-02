plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "net.pitecan.poboxime"
    compileSdk = 34
    ndkVersion = "26.1.10909125"

    // Fixed debug keystore committed to the repo (the standard
    // Android debug key). Without this, every CI runner generates
    // a fresh throwaway debug key, so each build is signed
    // differently and Android refuses to install it as an update
    // over the previous build. With a fixed key, CI builds can be
    // installed in place one after another.
    signingConfigs {
        getByName("debug") {
            storeFile = file("debug.keystore")
            storePassword = "android"
            keyAlias = "androiddebugkey"
            keyPassword = "android"
        }
    }

    defaultConfig {
        applicationId = "net.pitecan.poboxime"
        minSdk = 26
        targetSdk = 34
        // versionCode comes from the VERSION_CODE environment
        // variable, which CI sets to the git commit count so every
        // CI build is monotonically newer than the last (Android
        // refuses in-place updates otherwise). Local builds fall
        // back to 1. versionName is bumped by hand per milestone.
        versionCode = System.getenv("VERSION_CODE")?.toIntOrNull() ?: 1
        versionName = "0.2.0-DK1"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
        externalNativeBuild {
            cmake {
                arguments += "-DANDROID_STL=none"
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
}
