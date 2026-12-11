// swag-probe: black-box "first frame on screen showing the marker" detector for the latency comparison
// (docs/design/COMPARISON.md section 4). MediaProjection mirror -> small ImageReader -> per-frame composition
// timestamp + mean luma of one region, CSV. No dependencies beyond the framework.
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.swagstream.probe"
    compileSdk = 36
    defaultConfig {
        applicationId = "com.swagstream.probe"
        minSdk = 33
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0"
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}
