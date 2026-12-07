plugins { id("com.android.application") }

android {
    namespace = "ch.plum.outlast"
    compileSdk = 35
    ndkVersion = "27.3.13750724"
    buildToolsVersion = "35.0.0"

    defaultConfig {
        applicationId = "ch.plum.outlast"
        minSdk = 29
        targetSdk = 35
        versionCode = 2
        versionName = "0.1.1"
        ndk { abiFilters += "arm64-v8a" }
    }

    buildFeatures { buildConfig = true }
    androidResources { noCompress += "bin" }
    packaging { jniLibs { useLegacyPackaging = true } }

    val ks = System.getenv("OL_KEYSTORE")
    signingConfigs {
        if (ks != null) create("own") {
            storeFile = file(ks)
            storePassword = System.getenv("OL_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("OL_KEY_ALIAS")
            keyPassword = System.getenv("OL_KEY_PASSWORD")
            enableV2Signing = true
            enableV3Signing = true
            enableV4Signing = false
        }
    }

    buildTypes {
        getByName("debug") { isDebuggable = true }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (ks != null) "own" else "debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
